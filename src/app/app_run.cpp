// The portable app (docs/android-port-spec.md §3.5). Formerly src/main.cpp; the Linux entry is
// now src/platform/linux/main.cpp and the Android entry src/platform/android/entry.cpp.
#include "app/app_run.hpp"

#include "app-window.h"
#include "app/config_bridge.hpp"
#include "app/end_hud_controller.hpp"
#include "app/key_controller.hpp"
#include "app/playlist_controller.hpp"
#include "app/queue_builder.hpp"
#include "app/queue_controller.hpp"
#include "app/renderer_policy.hpp"
#include "app/settings_controller.hpp"
#include "app/cloud_controller.hpp"
#include "app/video_output.hpp"
#include "fs_util.hpp"
#include "mpvx/config.hpp"
#include "mpvx/core.hpp"
#include "mpvx/library.hpp"
#include "mpvx/media_meta.hpp"
#include "mpvx/player.hpp"
#include "mpvx/playlists.hpp"
#include "mpvx/queue.hpp"
#include "mpvx/reflect.hpp"
#include "mpvx/platform/debug_flag.hpp"
#include "mpvx/platform/paths.hpp"
#include "mpvx/renderer.hpp"
#include "mpvx/thread_check.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <memory>
#include <optional>
#include <print>
#include <ranges>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// GUI-thread-only controller managing persistent nested VectorModels and O(1) cell updates.
// Glass library additions (docs/glass-visual-language-ui-spec.md): card metadata (§10.4),
// ambient color (§6), the hero candidate and still (§9), the grid model (§10.7 G6) and keyboard
// focus by (section, id) (§11.2, §14 E5/E8).
class PickerUiController {
public:
    explicit PickerUiController(slint::ComponentHandle<MainWindow> ui)
        : ui_(std::move(ui))
        , folders_model_(std::make_shared<slint::VectorModel<FolderNode>>())
        , breadcrumbs_model_(std::make_shared<slint::VectorModel<slint::SharedString>>())
        , continue_model_(std::make_shared<slint::VectorModel<VideoEntry>>())
        , direct_rows_model_(std::make_shared<slint::VectorModel<VideoGridRow>>())
        , shelves_model_(std::make_shared<slint::VectorModel<ShelfSection>>())
        , hero_model_(std::make_shared<slint::VectorModel<VideoEntry>>())
    {
        ui_->set_picker_folders(folders_model_);
        ui_->set_picker_breadcrumbs(breadcrumbs_model_);
        ui_->set_picker_continue_watching(continue_model_);
        ui_->set_picker_direct_video_rows(direct_rows_model_);
        ui_->set_picker_shelves(shelves_model_);
        ui_->set_picker_hero(hero_model_);
    }

    void set_library(std::shared_ptr<mpvx::LibraryService> library) { library_ = std::move(library); }
    void set_active_media_path(std::shared_ptr<const std::string> p) { active_media_path_ = std::move(p); }

    void apply_snapshot(const std::shared_ptr<const mpvx::LibraryViewSnapshot>& snap) {
        if (!snap) return;
        const bool nav_changed = !last_snapshot_ || last_snapshot_->nav_kind != snap->nav_kind ||
            snap->arena.view(snap->current_folder_path) != last_snapshot_->arena.view(last_snapshot_->current_folder_path);
        // A rescan of the view on screen (back from the player, a Drive sync, a search
        // keystroke) publishes Stage 1, which has no shelves or Continue Watching yet, then
        // Stage 2. Applying Stage 1 would flash those sections empty and rebuild every card
        // twice, so the complete view stays until Stage 2 replaces it.
        if (!nav_changed && !snap->shelves_complete && last_snapshot_->shelves_complete) return;
        last_snapshot_ = snap;
        ++scan_gen_;
        key_to_cells_.clear();
        if (nav_changed) {
            focus_ = {};
            hero_pinned_key_ = 0;  // the hero is pinned per Home visit (§14 E7)
            hero_pinned_from_cw_ = false;
        }

        ui_->set_active_nav_kind(mpvx::enum_cast<PickerNavKind>(snap->nav_kind));
        ui_->set_current_folder_path(slint::SharedString(snap->arena.view(snap->current_folder_path)));
        ui_->set_picker_scanning(!snap->shelves_complete);

        // Sidebar folders
        std::vector<FolderNode> fnodes;
        fnodes.reserve(snap->sidebar_folders.size());
        for (const auto& f : snap->sidebar_folders) {
            fnodes.push_back(FolderNode{
                slint::SharedString(snap->arena.view(f.path)),
                slint::SharedString(snap->arena.view(f.name)),
                f.depth,
                f.has_children,
                f.expanded,
                f.selected,
                f.icon == mpvx::SourceIcon::Cloud,
                f.availability != mpvx::SourceAvailability::Ready,
                {},
                false,
                slint::SharedString(snap->arena.view(f.tooltip)),
            });
            if (const auto badge = snap->arena.view(f.badge); !badge.empty()) {
                fnodes.back().badge = slint::Image::load_from_path(slint::SharedString(badge));
                fnodes.back().has_badge = true;
            }
        }
        folders_model_->set_vector(std::move(fnodes));

        // Breadcrumbs
        std::vector<slint::SharedString> crumbs;
        crumbs.reserve(snap->breadcrumbs.size());
        std::string location;  // "Location: Videos, Anime" for screen readers (spec §3.3)
        for (const auto& bc : snap->breadcrumbs) {
            const auto name = snap->arena.view(bc);
            if (!location.empty()) location += ", ";
            location += name;
            crumbs.emplace_back(name);
        }
        breadcrumbs_model_->set_vector(std::move(crumbs));
        ui_->set_picker_breadcrumb_label(slint::SharedString(location));

        // Hero candidate (§9.1): chosen before Continue Watching is filled so the candidate can
        // be left out of it and cell indices stay correct (§14 E6).
        const mpvx::ScannedVideoItem* hero = choose_hero(*snap);
        const uint64_t hero_key = hero ? hero->cache_key : 0;
        const bool hero_changed = (hero_key != hero_key_);
        if (hero_changed) {
            hero_key_ = hero_key;
            hero_still_is_full_ = false;
            ui_->set_picker_has_hero_still(false);
            // Instant fallback from an already-loaded thumbnail: no new thumbnail update will
            // arrive for it, so build the cropped still here (§9.2).
            if (auto it = cached_images_.find(hero_key); hero && it != cached_images_.end()) {
                if (auto px = it->second.to_rgba8(); px && px->width() > 0 && px->height() > 0) {
                    ui_->set_picker_hero_still(slint::Image(mpvx::make_hero_still(*px, 640, 268)));
                    ui_->set_picker_has_hero_still(true);
                }
            }
        }
        // Also retry when a Drive account finishes connecting and triggers a rescan while the
        // full hero still hasn't arrived yet.
        if (hero && library_ && (hero_changed || !hero_still_is_full_)) {
            library_->request_hero_still(hero->cache_key, std::string(snap->arena.view(hero->id_hex)),
                                         std::string(snap->arena.view(hero->path)));
        }
        if (hero) {
            sync_rows(*hero_model_, {to_video_entry(*hero, snap->arena)});
            key_to_cells_[hero->cache_key].push_back(ModelCellRef{hero_model_, 0});
        } else {
            sync_rows(*hero_model_, {});
        }

        // Continue Watching (minus the hero)
        std::vector<VideoEntry> cw_items;
        cw_items.reserve(snap->continue_watching.size());
        for (const auto& item : snap->continue_watching) {
            if (hero && item.cache_key == hero->cache_key) continue;
            key_to_cells_[item.cache_key].push_back(ModelCellRef{continue_model_, cw_items.size()});
            cw_items.push_back(to_video_entry(item, snap->arena));
        }
        sync_rows(*continue_model_, std::move(cw_items));

        // Direct Video Rows (chunked by grid_columns_)
        rebuild_direct_rows(*snap);

        // Subcategory Shelves (each backed by a persistent inner VectorModel<VideoEntry>). The same
        // shelves as last time keep their models, so shelf scroll positions and cards survive.
        const bool same_shelves = shelves_model_->row_count() == snap->shelves.size() &&
                                  shelf_models_.size() == snap->shelves.size() &&
            std::ranges::all_of(std::views::iota(size_t{0}, snap->shelves.size()), [&](size_t k) {
                const auto row = shelves_model_->row_data(k);
                return row && std::string_view(row->folder_path) == snap->arena.view(snap->shelves[k].folder_path);
            });
        if (!same_shelves) shelf_models_.clear();
        std::vector<ShelfSection> shelf_sections;
        shelf_sections.reserve(snap->shelves.size());
        for (size_t k = 0; k < snap->shelves.size(); ++k) {
            const auto& sh = snap->shelves[k];
            auto inner_model = same_shelves ? shelf_models_[k] : std::make_shared<slint::VectorModel<VideoEntry>>();
            std::vector<VideoEntry> items;
            items.reserve(sh.items.size());
            for (size_t i = 0; i < sh.items.size(); ++i) {
                const auto& item = sh.items[i];
                items.push_back(to_video_entry(item, snap->arena));
                key_to_cells_[item.cache_key].push_back(ModelCellRef{inner_model, i});
            }
            sync_rows(*inner_model, std::move(items));
            if (!same_shelves) shelf_models_.push_back(inner_model);
            shelf_sections.push_back(ShelfSection{
                slint::SharedString(snap->arena.view(sh.folder_path)),
                slint::SharedString(snap->arena.view(sh.title)),
                sh.total_count,
                inner_model,
            });
        }
        sync_rows(*shelves_model_, std::move(shelf_sections));

        refresh_now_playing();
        rebuild_sections();
        resolve_focus();  // §14 E8: re-resolve by (section, id) after every rebuild
    }

    void apply_thumbnail_updates(std::vector<mpvx::ThumbnailUpdate> updates) {
        for (auto& u : updates) {
            if (u.invalidated) {
                cached_images_.erase(u.cache_key);
                ambient_by_key_.erase(u.cache_key);
                bleed_by_key_.erase(u.cache_key);
                if (u.cache_key == hero_key_) {
                    hero_still_is_full_ = false;
                    ui_->set_picker_has_hero_still(false);
                }
                ++scan_gen_;
                if (auto it = key_to_cells_.find(u.cache_key); it != key_to_cells_.end()) {
                    for (const auto& cell : it->second) {
                        if (cell.row_index >= cell.model->row_count()) continue;
                        auto entry_opt = cell.model->row_data(cell.row_index);
                        if (!entry_opt.has_value()) continue;
                        VideoEntry entry = *entry_opt;
                        entry.has_thumbnail = false;
                        entry.has_ambient = false;
                        entry.has_bleed = false;
                        entry.thumb_request = static_cast<int>(scan_gen_);
                        cell.model->set_row_data(cell.row_index, entry);
                    }
                }
                continue;
            }
            slint::Image img;
            if (u.has_pixels && u.pixels.width() > 0 && u.pixels.height() > 0) {
                img = slint::Image(u.pixels);
                cached_images_[u.cache_key] = img;
                // Instant hero fallback: the thumbnail, cropped to 2.39:1, until the full-size
                // still arrives (§9.2).
                if (u.cache_key == hero_key_ && !hero_still_is_full_) {
                    ui_->set_picker_hero_still(slint::Image(mpvx::make_hero_still(u.pixels, 640, 268)));
                    ui_->set_picker_has_hero_still(true);
                }
            }
            if (mpvx::ambient_state(u.ambient_rgba) != mpvx::kAmbientNotComputed) {
                ambient_by_key_[u.cache_key] = u.ambient_rgba;
            }
            slint::Image bleed_img;
            if (u.has_bleed && u.bleed.width() > 0) {
                bleed_img = slint::Image(u.bleed);
                bleed_by_key_[u.cache_key] = bleed_img;
            }
            auto it = key_to_cells_.find(u.cache_key);
            if (it == key_to_cells_.end()) continue;

            for (const auto& cell : it->second) {
                if (cell.row_index >= cell.model->row_count()) continue;
                auto entry_opt = cell.model->row_data(cell.row_index);
                if (!entry_opt.has_value()) continue;
                VideoEntry entry = *entry_opt;
                if (u.has_pixels) {
                    entry.thumbnail = img;
                    entry.has_thumbnail = true;
                }
                if (u.duration_sec > 0.0) {
                    entry.duration_sec = static_cast<float>(u.duration_sec);
                    entry.duration_text = slint::SharedString(u.duration_text);
                }
                if (auto r = mpvx::resolution_label(u.width, u.height); !r.empty()) entry.res_label = slint::SharedString(r);
                if (auto c = mpvx::codec_label(u.codec); !c.empty()) entry.codec_label = slint::SharedString(c);
                set_ambient(entry, u.ambient_rgba);
                if (u.has_bleed) {
                    entry.bleed = bleed_img;
                    entry.has_bleed = true;
                }
                cell.model->set_row_data(cell.row_index, entry);
            }
        }
        refresh_focused_entry();
        refresh_now_playing();
    }

    // Leaving the player for the library starts a new Home visit (§14 E7): the next snapshot
    // picks the hero afresh, so the video just watched leads instead of the one pinned before.
    void start_home_visit() { unpin_hero(); }

    void unpin_hero() {
        hero_pinned_key_ = 0;
        hero_pinned_from_cw_ = false;
    }

    void unpin_hero_if_path(std::string_view path) {
        if (hero_pinned_key_ == 0 || path.empty()) return;
        if (hero_model_->row_count() > 0) {
            if (auto h = hero_model_->row_data(0);
                h && (std::string_view(h->path) == path ||
                      mpvx::history_key_for(std::string_view(h->path)) == mpvx::history_key_for(path))) {
                unpin_hero();
            }
        }
    }

    // Forget the current hero so the next snapshot requests its still again (thumbnails
    // re-enabled in Settings).
    void invalidate_hero() {
        hero_key_ = 0;
        hero_still_is_full_ = false;
    }

    // Full-size hero still from the library worker (§9.2), cropped to 2.39:1.
    void apply_hero_still(uint64_t cache_key, slint::SharedPixelBuffer<slint::Rgba8Pixel> pixels) {
        if (cache_key != hero_key_ || pixels.width() == 0) return;
        hero_still_is_full_ = true;
        ui_->set_picker_hero_still(slint::Image(pixels));
        ui_->set_picker_has_hero_still(true);
    }

    // Column change: only the direct-video rows depend on it (§10.7 G6). Continue Watching and
    // shelves keep their models, so shelf scroll positions and card instances survive.
    void set_grid_columns(int cols) {
        const int clamped = std::clamp(cols, 1, 8);
        if (clamped == grid_columns_) return;
        grid_columns_ = clamped;
        if (last_snapshot_) {
            // Drop the old row cells from the update index, then re-chunk.
            for (auto& [key, cells] : key_to_cells_) {
                std::erase_if(cells, [this](const ModelCellRef& c) { return row_models_.contains(c.model.get()); });
            }
            rebuild_direct_rows(*last_snapshot_);
            rebuild_sections();
            resolve_focus();
        }
        // Acknowledge after the rows exist: Slint sizes cards from this value (G1).
        ui_->set_picker_grid_columns(grid_columns_);
    }

    [[nodiscard]] std::optional<std::string> breadcrumb_path_at(int index) const {
        if (!last_snapshot_ || index < 0 ||
            static_cast<size_t>(index) >= last_snapshot_->breadcrumb_paths.size()) {
            return std::nullopt;
        }
        return std::string(last_snapshot_->arena.view(last_snapshot_->breadcrumb_paths[static_cast<size_t>(index)]));
    }

    // The library's display title for a video on screen, so a load shows it straight away
    // (a Drive file's URI only carries its id; mpv learns the name once the stream opens).
    [[nodiscard]] std::optional<std::string> title_for_path(std::string_view path) const {
        if (!last_snapshot_ || path.empty()) return std::nullopt;
        const auto& snap = *last_snapshot_;
        auto find_in = [&](const std::vector<mpvx::ScannedVideoItem>& items) -> std::string_view {
            for (const auto& item : items) {
                if (snap.arena.view(item.path) == path) {
                    const auto t = snap.arena.view(item.title);
                    if (!t.empty()) return t;
                }
            }
            return {};
        };
        if (const auto t = find_in(snap.continue_watching); !t.empty()) return std::string(t);
        if (const auto t = find_in(snap.direct_videos); !t.empty()) return std::string(t);
        for (const auto& sh : snap.shelves) {
            if (const auto t = find_in(sh.items); !t.empty()) return std::string(t);
        }
        return std::nullopt;
    }

    // ---------------------------------------------------------------- keyboard focus (§11)
    void clear_focus() {
        focus_ = {};
        publish_focus(false);
    }

    void set_shelf_first_visible(std::string key, int index) { first_visible_[std::move(key)] = std::max(0, index); }

    // 0 left, 1 right, 2 up, 3 down
    void focus_move(int dir) {
        if (sections_.empty()) return;
        int si = -1;
        int idx = -1;
        locate_focus(si, idx);
        if (si < 0) {
            set_focus(0, 0, true);
            return;
        }
        const Section& s = sections_[static_cast<size_t>(si)];
        const int n = static_cast<int>(s.cells.size());
        const int cols = std::max(1, grid_columns_);
        switch (dir) {
        case 0:
            if (idx > 0) set_focus(si, idx - 1, true);
            break;
        case 1:
            if (idx + 1 < n) set_focus(si, idx + 1, true);
            break;
        case 2:
            if (s.kind == SectionKind::Grid && idx >= cols) {
                set_focus(si, idx - cols, true);
            } else if (si > 0) {
                enter_section(si - 1, visual_column(s, idx), /*from_above=*/false);
            }
            break;
        case 3:
            if (s.kind == SectionKind::Grid && idx / cols < (n - 1) / cols) {
                set_focus(si, std::min(n - 1, idx + cols), true);
            } else if (si + 1 < static_cast<int>(sections_.size())) {
                enter_section(si + 1, visual_column(s, idx), /*from_above=*/true);
            }
            break;
        default:
            break;
        }
    }

    void focus_hero() {
        if (sections_.empty()) return;
        set_focus(0, 0, true);
    }

    // Enter on the focused card: same as a click (precomputed resumable from C++).
    void focus_activate() {
        auto entry = focused_entry();
        if (!entry) return;
        const bool resume = entry->resumable;
        const std::string section = entry->entry_id.empty() ? focus_.section
                                                            : std::string(mpvx::app::kEntrySectionPrefix) + std::string(entry->entry_id);
        ui_->invoke_picker_video_clicked(entry->path, resume, slint::SharedString(section));
    }

    // What the library knows about a video on screen (playlist entries copy it, §5.1).
    struct VideoInfo {
        std::string title;
        double duration_sec = 0;
        uint64_t size = 0;
        bool unavailable = false;
        std::string unavailable_reason;
    };
    [[nodiscard]] std::optional<VideoInfo> video_info(std::string_view path) const {
        if (!last_snapshot_ || path.empty()) return std::nullopt;
        const auto& snap = *last_snapshot_;
        auto find_in = [&](const std::vector<mpvx::ScannedVideoItem>& items) -> const mpvx::ScannedVideoItem* {
            for (const auto& item : items) {
                if (snap.arena.view(item.path) == path) return &item;
            }
            return nullptr;
        };
        const mpvx::ScannedVideoItem* found = find_in(snap.direct_videos);
        if (!found) found = find_in(snap.continue_watching);
        for (const auto& sh : snap.shelves) {
            if (found) break;
            found = find_in(sh.items);
        }
        if (!found) return std::nullopt;
        return VideoInfo{
            mpvx::video_display_title(snap.arena.view(found->title), snap.arena.view(found->episode_code)),
            found->duration_sec, found->file_size, found->unavailable,
            std::string(snap.arena.view(found->unavailable_reason))};
    }

    // The playlist on screen (LibraryNavKind::Playlist), or "".
    [[nodiscard]] std::string viewed_playlist() const {
        if (!last_snapshot_ || last_snapshot_->nav_kind != mpvx::LibraryNavKind::Playlist) return {};
        return std::string(last_snapshot_->arena.view(last_snapshot_->current_folder_path));
    }

    // The first entry Play in a playlist view starts at: (path, "entry:<id>"), skipping
    // unavailable entries (§5.6).
    [[nodiscard]] std::optional<std::pair<std::string, std::string>> first_playable_entry() const {
        if (viewed_playlist().empty()) return std::nullopt;
        const auto& snap = *last_snapshot_;
        for (const auto& item : snap.direct_videos) {
            if (item.unavailable) continue;
            return std::pair{std::string(snap.arena.view(item.path)),
                             std::string(mpvx::app::kEntrySectionPrefix) + std::string(snap.arena.view(item.entry_id))};
        }
        return std::nullopt;
    }

    // The queue a card click starts (docs/playlists-queue-spec.md §3.1). `section` is the card's
    // keyboard-focus section id ("hero", "cw", "grid", or a shelf folder path).
    [[nodiscard]] mpvx::app::QueueRequest queue_for_click(std::string_view section, std::string_view path) const {
        if (!last_snapshot_) return mpvx::app::lone_queue(std::string(path), title_for_path(path).value_or(""));
        return mpvx::app::build_picker_queue(*last_snapshot_, section, path);
    }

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

    static void set_ambient(VideoEntry& ve, uint32_t packed) {
        if (mpvx::ambient_state(packed) == mpvx::kAmbientValid) {
            ve.ambient = slint::Color::from_rgb_uint8(packed & 0xFF, (packed >> 8) & 0xFF, (packed >> 16) & 0xFF);
            ve.has_ambient = true;
        } else if (mpvx::ambient_state(packed) == mpvx::kAmbientNeutral) {
            ve.has_ambient = false;
        }
    }

    [[nodiscard]] VideoEntry to_video_entry(
        const mpvx::ScannedVideoItem& item,
        const mpvx::StringArena& arena) const
    {
        VideoEntry ve;
        ve.id = slint::SharedString(arena.view(item.id_hex));
        ve.path = slint::SharedString(arena.view(item.path));
        ve.title = slint::SharedString(arena.view(item.title));
        ve.subtitle = slint::SharedString(arena.view(item.subtitle));
        ve.duration_text = slint::SharedString(arena.view(item.duration_text));
        ve.duration_sec = static_cast<float>(item.duration_sec);
        ve.position_sec = static_cast<float>(item.position_sec);
        ve.progress = item.progress;
        ve.resumable = item.resumable;
        ve.watched = item.watched;
        ve.episode_line = slint::SharedString(arena.view(item.episode_line));
        ve.episode_code = slint::SharedString(arena.view(item.episode_code));
        ve.raw_name = slint::SharedString(arena.view(item.raw_name));
        ve.res_label = slint::SharedString(arena.view(item.res_label));
        ve.codec_label = slint::SharedString(arena.view(item.codec_label));
        ve.entry_id = slint::SharedString(arena.view(item.entry_id));
        ve.unavailable = item.unavailable;
        ve.unavailable_reason = slint::SharedString(arena.view(item.unavailable_reason));
        uint32_t ambient = item.ambient_rgba;
        if (auto a = ambient_by_key_.find(item.cache_key); a != ambient_by_key_.end()) ambient = a->second;
        set_ambient(ve, ambient);
        if (auto b = bleed_by_key_.find(item.cache_key); b != bleed_by_key_.end()) {
            ve.bleed = b->second;
            ve.has_bleed = true;
        }
        if (auto it = cached_images_.find(item.cache_key); it != cached_images_.end()) {
            ve.thumbnail = it->second;
            ve.has_thumbnail = true;
        } else {
            ve.has_thumbnail = false;
            ve.thumb_request = static_cast<int>(scan_gen_);
        }
        return ve;
    }

    void rebuild_direct_rows(const mpvx::LibraryViewSnapshot& snap) {
        std::vector<VideoGridRow> rows;
        const size_t cols = static_cast<size_t>(std::max(1, grid_columns_));
        const size_t total = snap.direct_videos.size();
        const size_t num_rows = (total + cols - 1) / cols;
        rows.reserve(num_rows);
        // Same row count: refill the existing row models in place (no card rebuild).
        const bool reuse = row_model_list_.size() == num_rows && direct_rows_model_->row_count() == num_rows;
        if (!reuse) row_model_list_.clear();
        row_models_.clear();
        grid_cells_.clear();
        grid_cells_.reserve(total);

        for (size_t r = 0; r < num_rows; ++r) {
            auto row_model = reuse ? row_model_list_[r] : std::make_shared<slint::VectorModel<VideoEntry>>();
            std::vector<VideoEntry> row_items;
            const size_t start = r * cols;
            const size_t end = std::min(total, start + cols);
            row_items.reserve(end - start);
            for (size_t i = start; i < end; ++i) {
                const auto& item = snap.direct_videos[i];
                row_items.push_back(to_video_entry(item, snap.arena));
                key_to_cells_[item.cache_key].push_back(ModelCellRef{row_model, i - start});
                grid_cells_.push_back(ModelCellRef{row_model, i - start});
            }
            sync_rows(*row_model, std::move(row_items));
            row_models_.insert(row_model.get());
            if (!reuse) row_model_list_.push_back(row_model);
            rows.push_back(VideoGridRow{static_cast<int>(r), row_model});
        }
        sync_rows(*direct_rows_model_, std::move(rows));
    }

    // Up Next (§9.1, watch-history spec §6.3): pinned per Home visit; otherwise the most recently
    // watched in-progress video, else the newest direct video. Only on Home without a search.
    const mpvx::ScannedVideoItem* choose_hero(const mpvx::LibraryViewSnapshot& snap) {
        if (snap.nav_kind != mpvx::LibraryNavKind::Home || !ui_->get_picker_search_query().empty()) {
            hero_pinned_key_ = 0;
            hero_pinned_from_cw_ = false;
            return nullptr;
        }
        auto find = [&](uint64_t key) -> const mpvx::ScannedVideoItem* {
            for (const auto& i : snap.continue_watching) if (i.cache_key == key) return &i;
            for (const auto& i : snap.direct_videos) if (i.cache_key == key) return &i;
            for (const auto& sh : snap.shelves) for (const auto& i : sh.items) if (i.cache_key == key) return &i;
            return nullptr;
        };
        if (hero_pinned_key_ != 0) {
            const auto* pinned = find(hero_pinned_key_);
            if (pinned && !pinned->watched && (!hero_pinned_from_cw_ || pinned->resumable)) {
                return pinned;
            }
            hero_pinned_key_ = 0;
            hero_pinned_from_cw_ = false;
        }
        const mpvx::ScannedVideoItem* pick = nullptr;
        if (!snap.continue_watching.empty()) {
            pick = &snap.continue_watching.front();
            hero_pinned_from_cw_ = true;
        } else {
            for (const auto& i : snap.direct_videos) {
                if (!pick || i.mtime_ns > pick->mtime_ns) pick = &i;
            }
            hero_pinned_from_cw_ = false;
        }
        hero_pinned_key_ = pick ? pick->cache_key : 0;
        return pick;
    }

    // Visual order, as VideoPicker lays it out (hero, Continue Watching, grid, shelves).
    void rebuild_sections() {
        sections_.clear();
        if (!last_snapshot_) return;
        const auto& snap = *last_snapshot_;
        auto ids_of = [](const std::vector<ModelCellRef>& cells) {
            std::vector<std::string> ids;
            ids.reserve(cells.size());
            for (const auto& c : cells) {
                auto e = c.model->row_data(c.row_index);
                // A playlist can hold a video twice: its entry id keeps focus distinct (§5.6, R11).
                ids.emplace_back(!e ? std::string() : !e->entry_id.empty() ? std::string(e->entry_id) : std::string(e->id));
            }
            return ids;
        };
        if (hero_model_->row_count() > 0) {
            Section s{"hero", SectionKind::Hero, {ModelCellRef{hero_model_, 0}}, {}};
            s.ids = ids_of(s.cells);
            sections_.push_back(std::move(s));
        }
        if (snap.nav_kind == mpvx::LibraryNavKind::Home && continue_model_->row_count() > 0) {
            Section s{"cw", SectionKind::Shelf, {}, {}};
            for (size_t i = 0; i < continue_model_->row_count(); ++i) s.cells.push_back({continue_model_, i});
            s.ids = ids_of(s.cells);
            sections_.push_back(std::move(s));
        }
        if (!grid_cells_.empty()) {
            Section s{"grid", SectionKind::Grid, grid_cells_, {}};
            s.ids = ids_of(s.cells);
            sections_.push_back(std::move(s));
        }
        for (size_t k = 0; k < snap.shelves.size() && k < shelf_models_.size(); ++k) {
            Section s{std::string(snap.arena.view(snap.shelves[k].folder_path)), SectionKind::Shelf, {}, {}};
            for (size_t i = 0; i < shelf_models_[k]->row_count(); ++i) s.cells.push_back({shelf_models_[k], i});
            if (s.cells.empty()) continue;
            s.ids = ids_of(s.cells);
            sections_.push_back(std::move(s));
        }
    }

    void locate_focus(int& si, int& idx) const {
        si = -1;
        idx = -1;
        if (focus_.section.empty()) return;
        for (size_t k = 0; k < sections_.size(); ++k) {
            if (sections_[k].key != focus_.section) continue;
            const auto& ids = sections_[k].ids;
            for (size_t i = 0; i < ids.size(); ++i) {
                if (ids[i] == focus_.id) {
                    si = static_cast<int>(k);
                    idx = static_cast<int>(i);
                    return;
                }
            }
        }
    }

    // After a rebuild: same (section, id), else the same index in the same section, else none.
    void resolve_focus() {
        if (focus_.section.empty()) {
            publish_focus(false);
            return;
        }
        int si = -1;
        int idx = -1;
        locate_focus(si, idx);
        if (si >= 0) {
            set_focus(si, idx, false);
            return;
        }
        for (size_t k = 0; k < sections_.size(); ++k) {
            if (sections_[k].key == focus_.section && !sections_[k].cells.empty()) {
                set_focus(static_cast<int>(k), std::clamp(focus_.index, 0, static_cast<int>(sections_[k].cells.size()) - 1), false);
                return;
            }
        }
        clear_focus();
    }

    [[nodiscard]] int visual_column(const Section& s, int idx) const {
        switch (s.kind) {
        case SectionKind::Hero: return 0;
        case SectionKind::Grid: return idx % std::max(1, grid_columns_);
        case SectionKind::Shelf: {
            const auto it = first_visible_.find(s.key);
            return std::max(0, idx - (it != first_visible_.end() ? it->second : 0));
        }
        }
        return 0;
    }

    void enter_section(int si, int col, bool from_above) {
        const Section& t = sections_[static_cast<size_t>(si)];
        const int n = static_cast<int>(t.cells.size());
        if (n == 0) return;
        int idx = 0;
        switch (t.kind) {
        case SectionKind::Hero: idx = 0; break;
        case SectionKind::Grid: {
            const int cols = std::max(1, grid_columns_);
            if (from_above) {
                idx = std::min(col, n - 1);
            } else {
                const int last_row_start = ((n - 1) / cols) * cols;
                idx = std::min(last_row_start + col, n - 1);
            }
            break;
        }
        case SectionKind::Shelf: {
            const auto it = first_visible_.find(t.key);
            idx = std::min(n - 1, (it != first_visible_.end() ? it->second : 0) + col);
            break;
        }
        }
        set_focus(si, idx, true);
    }

    void set_focus(int si, int idx, bool scroll) {
        const Section& s = sections_[static_cast<size_t>(si)];
        focus_.section = s.key;
        focus_.id = s.ids[static_cast<size_t>(idx)];
        focus_.index = idx;
        publish_focus(scroll);
    }

    [[nodiscard]] std::optional<VideoEntry> focused_entry() const {
        int si = -1;
        int idx = -1;
        locate_focus(si, idx);
        if (si < 0) return std::nullopt;
        const auto& c = sections_[static_cast<size_t>(si)].cells[static_cast<size_t>(idx)];
        return c.model->row_data(c.row_index);
    }

    void refresh_focused_entry() {
        if (auto e = focused_entry()) ui_->set_picker_focused_entry(*e);
    }

    void publish_focus(bool scroll) {
        ui_->set_picker_focused_section(slint::SharedString(focus_.section));
        ui_->set_picker_focused_id(slint::SharedString(focus_.id));
        if (auto e = focused_entry()) ui_->set_picker_focused_entry(*e);
        if (scroll && focus_.section == "grid" && focus_.index >= 0) {
            ui_->set_picker_grid_scroll_row(focus_.index / std::max(1, grid_columns_));
            ui_->set_picker_grid_scroll_serial(++grid_scroll_serial_);
        }
    }

    // Bleed of the playing video, behind the library while the mini player runs (§6.3).
    void refresh_now_playing() {
        const std::string playing = active_media_path_ ? *active_media_path_ : std::string();
        uint64_t key = 0;
        if (!playing.empty() && last_snapshot_) {
            const auto& snap = *last_snapshot_;
            auto check = [&](const mpvx::ScannedVideoItem& i) {
                if (snap.arena.view(i.path) != playing) return false;
                key = i.cache_key;
                return true;
            };
            bool found = false;
            for (const auto& i : snap.continue_watching) if (!found) found = check(i);
            for (const auto& i : snap.direct_videos) if (!found) found = check(i);
            for (const auto& sh : snap.shelves) for (const auto& i : sh.items) if (!found) found = check(i);
        }
        const auto it = key != 0 ? bleed_by_key_.find(key) : bleed_by_key_.end();
        const bool has = it != bleed_by_key_.end();
        ui_->set_picker_now_playing_has_bleed(has);
        if (has) ui_->set_picker_now_playing_bleed(it->second);
    }

    slint::ComponentHandle<MainWindow> ui_;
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
    std::unordered_map<uint64_t, slint::Image> cached_images_;
    std::unordered_map<uint64_t, uint32_t> ambient_by_key_;
    std::unordered_map<uint64_t, slint::Image> bleed_by_key_;

    uint64_t hero_key_{0};
    uint64_t hero_pinned_key_{0};
    bool hero_pinned_from_cw_{false};
    bool hero_still_is_full_{false};

    std::vector<Section> sections_;
    Focus focus_;
    std::unordered_map<std::string, int> first_visible_;
    int grid_scroll_serial_{0};
};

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
                         std::shared_ptr<std::string> active_media_path)
        : ui_(std::move(ui))
        , player_(std::move(player))
        , renderer_(std::move(renderer))
        , library_(std::move(library))
        , active_media_path_(std::move(active_media_path))
    {}

    // --- Render-target sizing ---

    void set_video_size(mpvx::VideoDisplaySize size) {
        aspect_ = size.aspect();
        if (auto ui = lock()) {
            (*ui)->set_video_aspect(size.valid() ? static_cast<float>(aspect_) : 16.0f / 9.0f);
        }
        if (mode_ != RenderTargetMode::FullToMini) {
            apply_target(); // never change the target while the shrink morph runs (§2.3 rule 4)
        }
    }

    void on_window_resized() {
        // Not during the shrink morph either (§2.3 rule 4): settle_shrink() and expand()
        // recompute the target from the current geometry.
        if (mode_ == RenderTargetMode::Full) apply_target();
    }

    void on_mini_geometry_changed() {
        if (mode_ == RenderTargetMode::Mini) apply_target();
    }

    // --- Transitions ---

    // Player -> Picker (Library button, Esc in the player). Playback continues in the tile.
    void enter_picker() {
        auto ui = lock();
        if (!ui) return;
        if (flush_progress_) flush_progress_(true);
        library_->request_refresh();
        (*ui)->set_active_popover(ActivePopover::None);

        // A file still opening (Drive files take seconds) gets the tile too: it shows the
        // loading spinner, then the video. on_tracks() closes it if the file has no video.
        const bool video_present = (player_->video_display_size().valid() &&
                                    player_->state() != mpvx::PlaybackState::Idle) ||
                                   player_->is_opening();
        if (!video_present) {
            // Nothing to show in a tile (no file, audio-only, idle): plain crossfade.
            // Audio keeps playing; the top bar's Now Playing pill is the way back.
            (*ui)->set_mini_state(MiniState::Hidden);
            (*ui)->set_view_mode(AppViewMode::Picker);
            return;
        }

        mode_ = RenderTargetMode::FullToMini;
        const uint64_t gen = ++target_gen_;
        ++shadow_gen_;
        (*ui)->set_mini_closing(false);
        (*ui)->set_mini_shadow(0.0f);
        (*ui)->set_mini_state(MiniState::Tile);
        (*ui)->set_view_mode(AppViewMode::Picker);

        // Settle detection (§5.3): the render target shrinks only once the morph is over.
        const auto shrink_ms = (*ui)->global<Theme>().get_mini_shrink_duration();
        slint::Timer::single_shot(std::chrono::milliseconds(shrink_ms + kSettleSlackMs),
                                  [weak = weak_from_this(), gen]() {
                                      if (auto self = weak.lock()) self->settle_shrink(gen);
                                  });
    }

    // Mini (tile or pill) or plain picker -> Player. Playback state is untouched, so
    // expanding from the pill stays paused (§4.2).
    void expand() {
        auto ui = lock();
        if (!ui) return;
        ++target_gen_;
        ++shadow_gen_;
        if (mode_ != RenderTargetMode::Full) {
            mode_ = RenderTargetMode::Full;
            apply_target(); // full size + forced redraw first, even while paused
        }
        (void)player_->set_mini_profile(false);
        renderer_->set_frame_cap(false);
        (*ui)->set_mini_shadow(0.0f);
        (*ui)->set_mini_closing(false);
        (*ui)->set_mini_state(MiniState::Hidden);
        (*ui)->set_view_mode(AppViewMode::Player);
        (*ui)->set_hud_visible(true);
        (*ui)->set_pointer_idle_ms(0);
    }

    // Loading another file from the picker leaves mini mode first (§3.3).
    void leave_for_load() {
        auto ui = lock();
        if (ui && (*ui)->get_mini_active()) expand();
    }

    // Tile ✕ / Ctrl+W: pause and collapse to the pill. The file stays loaded (§3.5).
    void minimize() {
        auto ui = lock();
        if (!ui || (*ui)->get_mini_state() != MiniState::Tile) return;
        ++shadow_gen_;
        if (flush_progress_) flush_progress_(true);
        library_->request_refresh();
        (void)player_->pause();
        renderer_->set_frame_cap(false);
        (*ui)->set_mini_shadow(0.0f);
        (*ui)->set_mini_state(MiniState::Pill);
    }

    void set_flush_callback(std::function<void(bool)> fn) { flush_progress_ = std::move(fn); }

    // Pill -> tile. `resume` for ▶ / Space; the pill body restores still paused.
    void restore(bool resume) {
        auto ui = lock();
        if (!ui || (*ui)->get_mini_state() != MiniState::Pill) return;
        (*ui)->set_mini_state(MiniState::Tile);
        if (resume) {
            (void)player_->play();
        }
        update_frame_cap();

        const uint64_t gen = ++shadow_gen_;
        const auto collapse_ms = (*ui)->global<Theme>().get_mini_collapse_duration();
        slint::Timer::single_shot(std::chrono::milliseconds(collapse_ms + kSettleSlackMs),
                                  [weak = weak_from_this(), gen]() {
                                      if (auto self = weak.lock()) self->settle_restore(gen);
                                  });
    }

    void set_fps_cap(bool enabled) {
        fps_cap_ = enabled;
        update_frame_cap();
    }

    // Called on the GUI thread with the latest playback state.
    void on_playback_state(mpvx::PlaybackState state) {
        auto ui = lock();
        if (!ui) return;
        const MiniState mini = (*ui)->get_mini_state();
        if (mini == MiniState::Hidden) return;

        if (state != mpvx::PlaybackState::Idle) {
            // Playback came back while fading out (e.g. a file loaded over IPC): stay mini.
            if ((*ui)->get_mini_closing()) cancel_close();
            // Pill => paused invariant (§3.5): an external resume restores the tile. A
            // pause requested by minimize() but not yet confirmed by mpv still reads as
            // Playing here, so only a resume that is also requested/observed counts.
            if (state == mpvx::PlaybackState::Playing && mini == MiniState::Pill && !player_->is_paused()) {
                restore(false);
            }
        } else if (player_->is_idle_active() && !(*ui)->get_mini_closing()) {
            // Only real idleness closes the mini player. END_FILE also reports Idle between
            // playlist entries (advance, loop-playlist), where playback continues (§3.7, §8).
            close_on_idle();
        }
    }

    // Track list changed. A tile opened while the file was loading (enter_picker) fades out if
    // the file turns out to be audio-only, like the plain crossfade enter_picker uses for audio.
    // An empty list is the previous file ending (END_FILE), not an answer about this one.
    void on_tracks(const std::vector<mpvx::MediaTrack>& tracks) {
        auto ui = lock();
        if (!ui || (*ui)->get_mini_state() == MiniState::Hidden || (*ui)->get_mini_closing()) return;
        if (tracks.empty() || std::ranges::any_of(tracks, [](const mpvx::MediaTrack& t) { return t.type == "video"; })) return;
        close_on_idle();
    }

private:
    static constexpr int64_t kSettleSlackMs = 40;

    std::optional<slint::ComponentHandle<MainWindow>> lock() const { return ui_.lock(); }

    // Largest video-aspect rectangle inside the window (full) or the tile (mini), in
    // physical pixels (§7.2).
    void apply_target() {
        auto ui = lock();
        if (!ui) return;
        auto& win = (*ui)->window();
        int dst_w = 0;
        int dst_h = 0;
        if (mode_ == RenderTargetMode::Mini) {
            const float scale = win.scale_factor();
            dst_w = static_cast<int>(std::lround((*ui)->get_mini_w() * scale));
            dst_h = static_cast<int>(std::lround((*ui)->get_mini_h() * scale));
        } else {
            const auto phys = win.size();
            dst_w = static_cast<int>(phys.width);
            dst_h = static_cast<int>(phys.height);
        }
        if (dst_w <= 0 || dst_h <= 0) return; // window not shown yet
        const auto [w, h] = mpvx::fit_aspect(dst_w, dst_h, aspect_);
        renderer_->set_target_size(w, h);
    }

    void settle_shrink(uint64_t gen) {
        if (gen != target_gen_ || mode_ != RenderTargetMode::FullToMini) return;
        auto ui = lock();
        if (!ui) return;
        mode_ = RenderTargetMode::Mini;
        apply_target();
        (void)player_->set_mini_profile(true);
        if ((*ui)->get_mini_state() == MiniState::Tile) {
            (*ui)->set_mini_shadow(1.0f); // a pill (minimized mid-shrink) has no shadow
        }
        update_frame_cap();
    }

    void settle_restore(uint64_t gen) {
        // While the shrink is still settling, settle_shrink() turns the shadow on instead.
        if (gen != shadow_gen_ || mode_ != RenderTargetMode::Mini) return;
        if (auto ui = lock(); ui && (*ui)->get_mini_state() == MiniState::Tile) {
            (*ui)->set_mini_shadow(1.0f);
        }
    }

    // Playback went idle or failed while mini: fade out in place, then leave mini mode (§8).
    void close_on_idle() {
        auto ui = lock();
        if (!ui) return;
        const uint64_t gen = ++target_gen_;
        ++shadow_gen_;
        renderer_->set_frame_cap(false);
        (*ui)->set_mini_shadow(0.0f);
        (*ui)->set_mini_closing(true);

        const auto fade_ms = (*ui)->global<Theme>().get_mini_close_fade_duration();
        slint::Timer::single_shot(std::chrono::milliseconds(fade_ms + kSettleSlackMs),
                                  [weak = weak_from_this(), gen]() {
                                      auto self = weak.lock();
                                      if (!self || gen != self->target_gen_) return;
                                      auto locked_ui = self->lock();
                                      if (!locked_ui) return;
                                      (*locked_ui)->set_mini_state(MiniState::Hidden);
                                      (*locked_ui)->set_mini_closing(false);
                                      self->mode_ = RenderTargetMode::Full;
                                      self->apply_target();
                                      (void)self->player_->set_mini_profile(false);
                                  });
    }

    // Undo close_on_idle() before its timer fires: fade back in, shadow and cap as before.
    void cancel_close() {
        auto ui = lock();
        if (!ui) return;
        ++target_gen_; // drops the pending close timer
        (*ui)->set_mini_closing(false);
        if (mode_ == RenderTargetMode::FullToMini) {
            // The close dropped the shrink's settle timer: settle once the morph is surely over.
            const uint64_t gen = target_gen_;
            const auto shrink_ms = (*ui)->global<Theme>().get_mini_shrink_duration();
            slint::Timer::single_shot(std::chrono::milliseconds(shrink_ms + kSettleSlackMs),
                                      [weak = weak_from_this(), gen]() {
                                          if (auto self = weak.lock()) self->settle_shrink(gen);
                                      });
            return;
        }
        if (mode_ == RenderTargetMode::Mini && (*ui)->get_mini_state() == MiniState::Tile) {
            (*ui)->set_mini_shadow(1.0f);
        }
        update_frame_cap();
    }

    // The cap applies only to a playing tile (§3.6); every other state runs at full rate.
    void update_frame_cap() {
        auto ui = lock();
        const bool tile = ui && (*ui)->get_mini_state() == MiniState::Tile;
        renderer_->set_frame_cap(fps_cap_ && tile && mode_ == RenderTargetMode::Mini);
    }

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

// A file or folder picker could not be shown at all (no portal, zenity or kdialog). Callable
// from the dialog thread: the toast is posted to the GUI thread.
void show_no_picker_toast(std::weak_ptr<mpvx::app::SettingsController> settings_weak, std::string hint) {
    slint::invoke_from_event_loop([settings_weak = std::move(settings_weak), hint = std::move(hint)]() {
        if (auto s = settings_weak.lock()) {
            s->show_notice(hint.empty() ? std::string("No file picker is available.") : hint);
        }
    });
}

} // namespace

int mpvx::app::run(AppPorts& ports, const AppArgs& args) {
    std::println("[{}] Starting {} v{} (C++26)", mpvx::APP_NAME, mpvx::APP_NAME, mpvx::APP_VERSION);
    const mpvx::platform::AppDirs& dirs = mpvx::platform::Paths{}.dirs();
    const std::string no_picker_hint = ports.no_picker_hint;

    // Configuration is loaded before the window exists: the values are needed for the first
    // frame, and a broken file never blocks startup (docs/configuration-ui-spec.md §9.2).
    const auto config_path = dirs.config / "config.toml";
    const auto state_path = dirs.state / "state.toml";
    auto config_store = std::make_shared<mpvx::ConfigStore>(mpvx::load_config(config_path), config_path);
    const mpvx::State initial_state = mpvx::load_state(state_path).state;
    for (const auto& p : config_store->problems()) {
        if (p.severity == mpvx::Severity::Info) continue;
        std::println(stderr, "[mpvx] {}:{}:{}: {}{}{}", config_path.string(), p.line, p.column, p.key,
                     p.key.empty() ? "" : ": ", p.message);
    }
    if (config_store->mode().read_only) {
        std::println(stderr, "[mpvx] Settings changes apply to this session only: {}", config_store->mode().reason);
    }
    const mpvx::Config& cfg = config_store->config();

    // Renderer policy (docs/glass-visual-language-ui-spec.md §3.2): must run before any Slint
    // object exists, because select_backend() only works before the first window.
    // Empty where the windowing backend is fixed (Android).
    std::shared_ptr<mpvx::app::RendererBoot> renderer_boot =
        ports.boot_renderer ? ports.boot_renderer(state_path, initial_state) : nullptr;

    auto main_window = MainWindow::create();
    auto ui_weak = slint::ComponentWeakHandle(main_window);
    main_window->global<Theme>().set_touch_mode(ports.touch_mode);
    mpvx::mark_gui_thread();  // thread-affinity guardrail (MPVX_ASSERT_GUI_THREAD)

    auto player = std::make_shared<mpvx::Player>();
    auto library = std::make_shared<mpvx::LibraryService>();
    auto picker_ui = std::make_shared<PickerUiController>(main_window);
    auto active_media_path = std::make_shared<std::string>();
    picker_ui->set_library(library);
    picker_ui->set_active_media_path(active_media_path);

#if MPVX_HAS_CLOUD
    // Google Drive (docs/google-drive-spec.md §3): created before any mpv handle, because the
    // player and the thumbnail extractors register gdrive:// right after mpv_initialize.
    mpvx::cloud::CloudOptions cloud_options;
    cloud_options.state_dir = dirs.state;
    cloud_options.cache_dir = dirs.cache;
    auto cloud = mpvx::cloud::CloudService::create(std::move(cloud_options));
    auto cloud_enabled = std::make_shared<std::atomic<bool>>(cfg.cloud.enabled);
    library->set_source_factory([cloud, cloud_enabled, platform_sources = ports.source_factory](
                                    std::string_view uri) -> std::shared_ptr<mpvx::LibrarySource> {
        if (mpvx::is_gdrive_uri(uri)) return cloud_enabled->load() ? cloud->make_source(uri) : nullptr;  // roots kept, not scanned
        return platform_sources ? platform_sources(uri) : nullptr;
    });
    library->set_mpv_handle_hook([cloud, protocols = ports.register_protocols](mpv_handle* h) {
        cloud->register_gdrive(h, /*is_player=*/false);
        if (protocols) protocols(h);
    });
#else
    if (ports.source_factory) library->set_source_factory(ports.source_factory);
    if (ports.register_protocols) library->set_mpv_handle_hook(ports.register_protocols);
#endif
    auto player_opts = mpvx::app::player_options(cfg, initial_state);
    if (ports.adjust_player_options) ports.adjust_player_options(player_opts);
#if MPVX_HAS_CLOUD
    player_opts.on_handle_created = [cloud, protocols = ports.register_protocols](mpv_handle* h) {
        cloud->register_gdrive(h, /*is_player=*/true);
        if (protocols) protocols(h);
    };
#else
    player_opts.on_handle_created = ports.register_protocols;
#endif
    auto init_res = player->initialize(player_opts);
    if (!init_res.has_value()) {
        std::println(stderr, "[mpvx] Error: Could not initialize MPV core: {}", init_res.error().message);
        if (renderer_boot) {
            // Not a renderer crash: put the state back as loaded, or the next launch would take the
            // leftover sentinel for one and fall back to a slower renderer.
            renderer_boot->finish_clean();
            (void)mpvx::write_file_atomic(state_path, mpvx::serialize_state(initial_state), /*durable=*/false);
        }
#if MPVX_HAS_CLOUD
        cloud->shutdown();
#endif
        return 1;
    }
    // Video output (spec §5.3.1): software frames on desktop, mpv's GL renderer on Android.
    auto renderer = mpvx::app::VideoOutput::create(player->handle(), ui_weak);

    // Initialize LibraryService off the GUI thread (Zero UI Locks)
    mpvx::LibraryServiceCallbacks lib_callbacks;
    lib_callbacks.on_snapshot = [picker_ui](std::shared_ptr<const mpvx::LibraryViewSnapshot> snap) {
        picker_ui->apply_snapshot(snap);
    };
    lib_callbacks.on_thumbnail_updates = [picker_ui](std::vector<mpvx::ThumbnailUpdate> updates) {
        picker_ui->apply_thumbnail_updates(std::move(updates));
    };
    // Hero still (glass spec §9.2): produced on the thumbnail worker, applied on the GUI thread.
    lib_callbacks.on_hero_still = [picker_ui](uint64_t key, slint::SharedPixelBuffer<slint::Rgba8Pixel> pixels) {
        slint::invoke_from_event_loop([picker_ui, key, pixels = std::move(pixels)]() mutable {
            picker_ui->apply_hero_still(key, std::move(pixels));
        });
    };
    std::weak_ptr<mpvx::LibraryService> lib_weak = library;
    lib_callbacks.on_schedule_ui_flush = [lib_weak]() {
        slint::invoke_from_event_loop([lib_weak]() {
            if (auto lib = lib_weak.lock()) {
                lib->flush_pending_updates_on_gui_thread();
            }
        });
    };
    // Before the first scan: thumbnails and watch-history policy must hold from the first frame.
    if (!cfg.library.thumbnails) library->set_thumbnails_enabled(false);
    library->set_watch_history_config(mpvx::app::watch_history_config(cfg));
    // Saved playlists (docs/playlists-queue-spec.md §5.2): user data under $XDG_DATA_HOME. The
    // library reads them for playlist views (§7.6), so the store exists before its first scan.
    auto playlist_store = std::make_shared<mpvx::PlaylistStore>(mpvx::PlaylistStore::Options{
        .dir = dirs.data / "playlists",
        .post = [](std::function<void()> fn) { slint::invoke_from_event_loop(std::move(fn)); },
        .coalesce = std::chrono::milliseconds(500),
        .now_ms = {},
    });
    library->set_playlist_reader(playlist_store);
    library->initialize(std::move(lib_callbacks), cfg.library.roots);
    (void)player->set_loop_mode(mpvx::enum_cast<mpvx::LoopMode>(cfg.playback.loop_mode));

    // Watch queue, End-of-video HUD and Autoplay (docs/playlists-queue-spec.md §3, §4). mpvx owns
    // the queue; mpv only ever holds the current file. GUI-thread only.
    auto queue = std::make_shared<mpvx::PlaybackQueue>();
    // Filled once start_playback exists: move through the queue (+1 Next, -1 Previous).
    auto queue_step = std::make_shared<std::function<void(int)>>();
    auto queue_wraps = [player]() { return player->loop_mode() == mpvx::LoopMode::Playlist; };
    auto end_hud = std::make_shared<mpvx::app::EndHudController>(
        ui_weak,
        mpvx::app::EndHudController::Hooks{
            .autoplay = [config_store]() { return config_store->config().playback.autoplay; },
            .autoplay_delay_s = [config_store]() { return config_store->config().playback.autoplay_delay; },
            .has_next = [queue, queue_wraps]() { return queue->peek_next(queue_wraps()) != nullptr; },
            .next_title =
                [queue, queue_wraps]() {
                    const auto* n = queue->peek_next(queue_wraps());
                    return n ? n->title : std::string();
                },
            .in_pill =
                [ui_weak]() {
                    auto ui = ui_weak.lock();
                    return ui && (*ui)->get_mini_state() == MiniState::Pill;
                },
            .play_next =
                [queue_step]() {
                    if (*queue_step) (*queue_step)(+1);
                },
        });
    // Up Next (§3.9): filled once the play path exists.
    auto queue_ui = std::make_shared<std::shared_ptr<mpvx::app::QueueController>>();
    // Next / Previous availability and titles for the controls bar (§3.2), the HUD and Up Next.
    // A URL mpv expanded itself keeps mpv's own playlist navigation (§3.6).
    auto sync_queue_ui = std::make_shared<std::function<void()>>(
        [ui_weak, queue, player, queue_wraps, end_hud, queue_ui]() {
            auto ui = ui_weak.lock();
            if (!ui) return;
            const bool mpv_list = player->playlist_count() > 1;
            const auto* next = queue->peek_next(queue_wraps());
            const auto* prev = queue->peek_prev();
            (*ui)->set_has_next(mpv_list || next != nullptr);
            (*ui)->set_has_prev(prev != nullptr);
            (*ui)->set_next_title(slint::SharedString(next ? next->title : std::string()));
            (*ui)->set_prev_title(slint::SharedString(prev ? prev->title : std::string()));
            end_hud->on_queue_changed();
            if (auto q = *queue_ui) q->refresh();
        });
    // Filled once the play path exists (PlaylistController needs start_playback).
    auto playlists_ui = std::make_shared<std::shared_ptr<mpvx::app::PlaylistController>>();
    auto set_autoplay = [config_store](bool on) {
        if (auto fid = mpvx::find_config_field("playback", "autoplay")) (void)config_store->set(*fid, mpvx::FieldValue{on});
    };

    auto config_persistence = std::make_shared<mpvx::app::ConfigPersistence>(config_store, library);
    config_store->on_dirty = [config_persistence]() { config_persistence->schedule(); };

    // Settings › Cloud, folder browser, save dialog, transfers (docs/google-drive-spec.md §8.2).
    auto settings_holder = std::make_shared<std::weak_ptr<mpvx::app::SettingsController>>();
    mpvx::app::CloudControllerDeps cloud_deps{
        .pick_json_file =
            [library](std::function<void(mpvx::DialogResult)> done) {
                mpvx::DialogRequest req{.title = "Import client_secret.json",
                                        .directory = false,
                                        .start_dir = {},
                                        .filters = {{"OAuth client (JSON)", {"*.json"}}}};
                library->open_media_file_dialog(std::move(req), [done = std::move(done)](mpvx::DialogResult r) {
                    slint::invoke_from_event_loop([done, r = std::move(r)]() { done(r); });
                });
            },
#if MPVX_HAS_CLOUD
        .open_url = [](const std::string& url) { mpvx::cloud::open_external(url); },
#else
        .open_url = [library](const std::string& url) { library->open_path(url); },
#endif
        .play = {},  // set below, once the play path exists
        .current_media_url =
            [active_media_path]() {
                const std::string& p = *active_media_path;
                return p.starts_with("http://") || p.starts_with("https://") ? p : std::string();
            },
        .current_ytdl_json = [player]() { return player->ytdl_json(); },
        .current_ytdl_format = [player]() { return player->ytdl_format(); },
        .notify =
            [settings_holder](std::string text) {
                if (auto s = settings_holder->lock()) s->show_notice(std::move(text));
            },
#if MPVX_HAS_CLOUD
        .desktop_notify = [](const std::string& t, const std::string& b) { mpvx::cloud::desktop_notify(t, b); },
#else
        .desktop_notify = {},
#endif
        .window_unfocused =
            [ui_weak]() {
                auto ui = ui_weak.lock();
                return ui && (*ui)->window().is_minimized();
            },
        .roots_needing_sign_in = [library]() { return library->roots_needing_sign_in(); },
        .library_changed = [library]() { library->request_refresh(); },
        .default_library_root = []() { return mpvx::resolve_xdg_videos_dir(); },
    };
    auto play_uri = std::make_shared<std::function<void(const std::string&)>>();
    cloud_deps.play = [play_uri](const std::string& uri) {
        if (*play_uri) (*play_uri)(uri);
    };
#if MPVX_HAS_CLOUD
    auto cloud_controller = mpvx::app::CloudController::install(main_window, cloud, config_store, std::move(cloud_deps));
#else
    auto cloud_controller = mpvx::app::CloudController::install(main_window, config_store, std::move(cloud_deps));
#endif
    cloud_controller->apply_config(cfg);

    // Settings view (spec §3, §5): every side effect that needs the player, library or
    // renderer goes through this runtime table.
    mpvx::app::SettingsRuntime settings_runtime{
        .set_mpv_property = [player](std::string_view name, std::string value) {
            (void)player->set_property_async(name, value);
        },
        .set_loop_mode = [player](mpvx::LoopModeSetting m) {
            (void)player->set_loop_mode(mpvx::enum_cast<mpvx::LoopMode>(m));
        },
        .set_library_roots =
            [library, ui_weak](const std::vector<std::string>& roots) {
                library->set_roots(roots);
                if (auto ui = ui_weak.lock()) (*ui)->set_library_root_missing(library->all_roots_missing());
            },
        .default_library_root = []() { return mpvx::resolve_xdg_videos_dir(); },
#if MPVX_HAS_CLOUD
        .pick_drive_folder = [cloud_controller](std::function<void(std::string)> done) {
            cloud_controller->pick_drive_folder(std::move(done));
        },
        .drive_folder_available =
            [cloud, cloud_enabled]() {
                if (!cloud_enabled->load()) return false;
                const auto accts = cloud->accounts();
                return std::ranges::any_of(accts, [](const mpvx::cloud::Account& a) {
                    return a.state == mpvx::cloud::AccountState::Connected && (a.can_read || a.can_write);
                });
            },
        .describe_drive_root = [cloud_controller](std::string_view uri) { return cloud_controller->describe_root(uri); },
        .set_cloud_config =
            [cloud_controller, cloud_enabled, library, config_store](const mpvx::CloudConfig& c) {
                cloud_controller->apply_config(config_store->config());
                if (cloud_enabled->exchange(c.enabled) != c.enabled) library->set_roots(config_store->config().library.roots);
            },
        .cloud_summary = [cloud_controller]() { return cloud_controller->settings_summary(); },
#else
        .pick_drive_folder = {},
        .drive_folder_available = {},
        .describe_drive_root = {},
        .set_cloud_config = {},
        .cloud_summary = {},
#endif
        .set_thumbnails_enabled =
            [library, picker_ui](bool on) {
                // Re-enabled: the refreshed snapshot must ask for the hero still again.
                if (on) picker_ui->invalidate_hero();
                library->set_thumbnails_enabled(on);
            },
        .set_watch_history_config =
            [library](const mpvx::WatchHistoryConfig& whc) {
                library->set_watch_history_config(whc);
            },
        .prune_missing_watch_history =
            [library](std::function<void(std::size_t)> done) {
                library->prune_missing_watch_history([done = std::move(done)](std::size_t removed) {
                    slint::invoke_from_event_loop([done, removed]() {
                        if (done) done(removed);
                    });
                });
            },
        .clear_watch_history =
            [library, picker_ui]() {
                picker_ui->unpin_hero();
                library->clear_watch_history();
            },
        .clear_thumbnail_cache = [library]() { library->clear_thumbnail_cache(); },
        .query_thumbnail_cache_size =
            [library](std::function<void(uint64_t)> done) {
                library->request_thumbnail_cache_size([done = std::move(done)](uint64_t bytes) {
                    slint::invoke_from_event_loop([done, bytes]() { done(bytes); });
                });
            },
        .pick_folder =
            [library](std::function<void(mpvx::DialogResult)> done) {
                library->open_external_folder_dialog([done = std::move(done)](mpvx::DialogResult result) {
                    slint::invoke_from_event_loop([done, result = std::move(result)]() { done(result); });
                });
            },
        .open_config_file =
            [library](const std::filesystem::path& path, std::string content) {
                // On T3, in order with the debounced config save: create if missing, then xdg-open.
                library->open_file_creating(path, std::move(content));
            },
        .set_video_handoff_paused =
            [renderer](bool paused) {
                renderer->set_handoff_paused(paused);
                if (!paused) renderer->request_redraw();
            },
        .retry_gpu_renderer =
            [renderer_boot]() {
                if (renderer_boot) renderer_boot->reset_to_gpu();
            },
        .autoplay_changed = [end_hud](bool on) { end_hud->on_autoplay_changed(on); },
        .background_audio_changed =
            [ui_weak, has_button = static_cast<bool>(ports.play_audio_in_background),
             notify = ports.background_audio_changed](bool on) {
                // The headphones button is the on-demand version of the setting (spec §5.4).
                if (auto ui = ui_weak.lock()) (*ui)->set_background_audio_button(has_button && !on);
                if (notify) notify(on);
            },
        .no_picker_hint = no_picker_hint,
    };
    auto settings = mpvx::app::SettingsController::install(main_window, config_store, config_persistence,
                                                           std::move(settings_runtime));
    *settings_holder = settings;

    // Keyboard: the C++ keymap replaces the former Slint if-chain (spec §8.7).
    std::weak_ptr<mpvx::app::SettingsController> settings_weak = settings;
    auto keys = mpvx::app::KeyController::install(
        main_window, cfg.keybinds,
        {.default_speed = [config_store]() { return config_store->config().playback.speed; },
         .open_settings =
             [settings_weak]() {
                 if (auto s = settings_weak.lock()) s->open(mpvx::SettingsPage::Overview);
             },
         .back_in_settings =
             [settings_weak]() {
                 auto s = settings_weak.lock();
                 if (s) s->close();
                 return s != nullptr;
             },
         .toggle_autoplay =
             [config_store, set_autoplay, settings_weak]() {
                 const bool on = !config_store->config().playback.autoplay;
                 set_autoplay(on);
                 if (auto s = settings_weak.lock()) s->show_notice(on ? "Autoplay on" : "Autoplay off");
             },
         .dismiss_end_hud =
             [end_hud, ui_weak]() {
                 auto ui = ui_weak.lock();
                 if (!ui || !(*ui)->get_end_hud_visible()) return false;
                 end_hud->dismiss();
                 return true;
             },
         .add_to_playlist =
             [playlists_ui](bool quick) {
                 if (auto c = *playlists_ui) quick ? c->quick_add() : c->open_popover("");
             },
         .toggle_queue =
             [queue_ui, ui_weak](bool mini) {
                 if (auto ui = ui_weak.lock()) (*ui)->set_queue_anchor_kind(mini ? 1 : 0);
                 if (auto q = *queue_ui) q->toggle();
             }});
    // The playlist empty state names the user's Add-to-playlist key (§5.6).
    // Weak: both callbacks below are owned by the store itself.
    auto refresh_playlist_hint = [ui_weak, store_weak = std::weak_ptr(config_store)]() {
        auto ui = ui_weak.lock();
        auto store = store_weak.lock();
        if (!ui || !store) return;
        const auto& b = store->config().keybinds[mpvx::Action::AddToPlaylist];
        (*ui)->set_add_to_playlist_hint(slint::SharedString(b.empty() ? std::string("the Add to playlist key")
                                                                      : mpvx::format_chord(b.front())));
    };
    refresh_playlist_hint();
    // Every surface that shows a shortcut follows the keymap: the dispatcher, the Keybinds
    // rows, the App Menu list and the tooltip hints (§6.8).
    config_store->on_keymap_changed = [keys, settings_weak, store_weak = std::weak_ptr(config_store), refresh_playlist_hint]() {
        if (auto store = store_weak.lock()) keys->set_keymap(store->config().keybinds);
        if (auto s = settings_weak.lock()) s->on_keymap_changed();
        refresh_playlist_hint();
    };
    main_window->on_refresh_library_clicked([library]() { library->request_refresh(); });

    mpvx::app::apply_preferences(*main_window, cfg);
    mpvx::app::apply_session_defaults(*main_window, cfg);
    mpvx::app::apply_state(*main_window, cfg, initial_state);
    // Touch mode: on a phone the sidebar covers most of the library, so it starts closed.
    if (ports.touch_mode) main_window->set_sidebar_open(false);
    settings->show_startup_problems();
    if (library->history_load_failed()) {
        settings->show_notice("Watch history could not be read; preserving existing file without overwriting.");
    }
    if (const auto broken = playlist_store->broken_files(); !broken.empty()) {
        // Quarantined as .broken, never deleted (§5.2).
        settings->show_notice(broken.size() == 1 ? std::format("Couldn't read playlist {}; it was kept as .broken.", broken.front())
                                                 : std::format("Couldn't read {} playlist files; they were kept as .broken.", broken.size()));
    }

    // Render tier (§3.2): chrome stays solid until the first frame confirms the renderer.
    if (renderer_boot) {
        renderer_boot->persist = [library, state_path, initial_state](const mpvx::RendererState& r) {
            mpvx::State st = initial_state;
            st.renderer = r;
            library->write_file(state_path, mpvx::serialize_state(st));
        };
        renderer_boot->attach(*main_window, [ui_weak](mpvx::app::RenderTier tier, std::string label, bool demoted) {
            auto ui = ui_weak.lock();
            if (!ui) return;
            (*ui)->global<Theme>().set_render_tier(static_cast<int>(tier));
            (*ui)->set_about_renderer(slint::SharedString(label));
            (*ui)->set_about_renderer_demoted(demoted);
        });
    } else {
        // Fixed GPU backend (Android: Skia on OpenGL ES).
        main_window->global<Theme>().set_render_tier(static_cast<int>(mpvx::app::RenderTier::Gpu));
        main_window->set_about_renderer(slint::SharedString(ports.renderer_label));
    }
    {
        // Missing library roots show the picker's empty state plus a Settings link (§10).
        main_window->set_library_root_missing(library->all_roots_missing());
    }


    // Mini player state machine; also owns render-target sizing (largest video-aspect
    // rectangle in physical pixels, so mpv never paints letterbox bars). GUI-thread only.
    auto mini = std::make_shared<MiniPlayerController>(ui_weak, player, renderer, library, active_media_path);
    mini->set_fps_cap(cfg.mini.fps_cap == mpvx::FpsCap::Fps30);


    // Helper to refresh normalized A/B markers on the UI thread
    auto refresh_ab_markers = [ui_weak, player]() {
        auto state = player->ab_loop_state();
        auto a = player->ab_loop_a();
        auto b = player->ab_loop_b();
        double dur = player->duration();

        float a_norm = (a.has_value() && dur > 0.0) ? static_cast<float>(std::clamp(*a / dur, 0.0, 1.0))
                     : a.has_value() ? 0.0f : -1.0f;
        float b_norm = (b.has_value() && dur > 0.0) ? static_cast<float>(std::clamp(*b / dur, 0.0, 1.0))
                     : b.has_value() ? 1.0f : -1.0f;

        slint::invoke_from_event_loop([ui_weak, state, a_norm, b_norm]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_ab_loop_state(mpvx::enum_cast<::AbLoopState>(state));
                ui->set_ab_loop_a_norm(a_norm);
                ui->set_ab_loop_b_norm(b_norm);
            }
        });
    };

    // Helper to refresh normalized chapter ticks and active chapter flag on the UI thread
    auto refresh_chapters = [ui_weak, player]() {
        auto chapters = player->chapters();
        double dur = player->duration();
        int active_chapter = player->current_chapter();

        slint::invoke_from_event_loop([ui_weak, chapters, dur, active_chapter]() {
            auto ui_opt = ui_weak.lock();
            if (!ui_opt) return;
            auto ui = *ui_opt;

            std::vector<ChapterItem> items;
            items.reserve(chapters.size());
            for (const auto& ch : chapters) {
                float norm = (dur > 0.0) ? static_cast<float>(std::clamp(ch.time / dur, 0.0, 1.0)) : 0.0f;
                items.push_back(ChapterItem{
                    ch.index,
                    slint::SharedString(ch.title),
                    slint::SharedString(mpvx::format_timestamp(ch.time)),
                    norm,
                    ch.index == active_chapter
                });
            }
            ui->set_chapters(std::make_shared<slint::VectorModel<ChapterItem>>(std::move(items)));
        });
    };

    // Playback progress coordinator (watch-history spec §4.1, §5.6, §5.7, §6.4):
    // - Uses atomic Player::progress_snapshot() (zero cross-file TOCTOU, zero hot-path syscalls)
    // - Tracks clear_epoch_at_last_advance so clearing history while paused never re-inserts on shutdown
    // - Coalesces 60 Hz on_time_pos ticks to >= 1.0 s / load_gen / threshold crossings
    struct ProgressTracker {
        std::mutex mu;
        uint64_t clear_epoch_at_last_advance{0};
        uint64_t last_observed_gen{0};
        double last_observed_pos{0.0};
        uint64_t last_recorded_gen{0};
        double last_recorded_pos{-1.0};
    };
    auto progress_tracker = std::make_shared<ProgressTracker>();
    progress_tracker->clear_epoch_at_last_advance = library->history_clear_epoch();

    auto flush_progress_and_frame = [player, renderer, library, progress_tracker](bool capture_frame) {
        const auto snap = player->progress_snapshot();
        if (!snap.can_record || snap.duration_sec <= 0.0 ||
            !std::isfinite(snap.duration_sec) || !std::isfinite(snap.position_sec)) {
            return;
        }
        {
            std::lock_guard lock(progress_tracker->mu);
            if (progress_tracker->clear_epoch_at_last_advance != library->history_clear_epoch()) {
                return;
            }
            progress_tracker->last_recorded_gen = snap.load_gen;
            progress_tracker->last_recorded_pos = snap.position_sec;
        }
        library->record_playback_progress(
            snap.canonical_key, snap.position_sec, snap.duration_sec,
            /*force_flush=*/true, /*key_is_canonical=*/true);
        if (capture_frame) {
            const auto whc = library->watch_history_config();
            if (whc.capture_playback_frames && whc.record_watch_history &&
                mpvx::is_watch_position_past_start(snap.position_sec, snap.duration_sec, whc.policy) &&
                !mpvx::is_watch_position_completed(snap.position_sec, snap.duration_sec, whc.policy)) {
                if (auto frame = renderer->latest_frame()) {
                    library->save_playback_frame(snap.path, std::move(*frame));
                }
            }
        }
    };
    mini->set_flush_callback(flush_progress_and_frame);

    mpvx::PlayerCallbacks callbacks;
    // Playback state for the platform (keep-screen-on, audio focus, PiP actions): reported on
    // change only.
    auto playing_reported = std::make_shared<std::optional<bool>>();
    auto report_playing = [playing_reported, hook = ports.playing_changed](bool playing) {
        if (!hook || *playing_reported == playing) return;
        *playing_reported = playing;
        hook(playing);
    };
    callbacks.on_state_changed = [ui_weak, player, renderer, mini, end_hud, flush_progress_and_frame,
                                  report_playing](mpvx::PlaybackState state) {
        if (state == mpvx::PlaybackState::Paused) {
            flush_progress_and_frame(true);
        }
        if (state == mpvx::PlaybackState::Idle) {
            // Playback ended without an explicit stop (e.g. error): keep libmpv's clear frame
            // and any resize redraws away from the UI until the next video is configured.
            renderer->suspend_output();
        }
        slint::invoke_from_event_loop([ui_weak, player, mini, end_hud, report_playing]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                const auto latest = player->state();
                ui->set_is_playing(latest == mpvx::PlaybackState::Playing);
                report_playing(latest == mpvx::PlaybackState::Playing);
                // Playing again (replay, Space in the tile) leaves the end (§4.3).
                if (latest == mpvx::PlaybackState::Playing && end_hud->ended()) end_hud->reset();
                if (latest == mpvx::PlaybackState::Idle) {
                    ui->set_has_video(false);
                    ui->set_is_buffering(false);
                }
                mini->on_playback_state(latest);
            }
        });
    };

    callbacks.on_buffering_changed = [ui_weak](bool buffering) {
        slint::invoke_from_event_loop([ui_weak, buffering]() {
            if (auto ui_opt = ui_weak.lock()) {
                (*ui_opt)->set_is_buffering(buffering);
            }
        });
    };

    callbacks.on_time_pos = [ui_weak, player, library, progress_tracker](double pos) {
        const auto snap = player->progress_snapshot();
        if (snap.can_record && snap.duration_sec > 0.0 &&
            std::isfinite(snap.duration_sec) && std::isfinite(snap.position_sec)) {
            const auto whc = library->watch_history_config();
            bool should_record = false;
            {
                std::lock_guard lock(progress_tracker->mu);
                const bool playing = !player->is_paused();
                if (snap.load_gen != progress_tracker->last_observed_gen) {
                    progress_tracker->last_observed_gen = snap.load_gen;
                    progress_tracker->last_observed_pos = snap.position_sec;
                    if (playing) {
                        progress_tracker->clear_epoch_at_last_advance = library->history_clear_epoch();
                    }
                } else if (playing && std::abs(snap.position_sec - progress_tracker->last_observed_pos) >= 0.25) {
                    progress_tracker->last_observed_pos = snap.position_sec;
                    progress_tracker->clear_epoch_at_last_advance = library->history_clear_epoch();
                }

                if (progress_tracker->clear_epoch_at_last_advance == library->history_clear_epoch()) {
                    const bool gen_changed = (snap.load_gen != progress_tracker->last_recorded_gen);
                    const bool delta_met = (std::abs(snap.position_sec - progress_tracker->last_recorded_pos) >= 1.0);
                    const bool crossed_start = !gen_changed &&
                        (mpvx::is_watch_position_past_start(progress_tracker->last_recorded_pos, snap.duration_sec, whc.policy) !=
                         mpvx::is_watch_position_past_start(snap.position_sec, snap.duration_sec, whc.policy));
                    const bool crossed_end = !gen_changed &&
                        (mpvx::is_watch_position_completed(progress_tracker->last_recorded_pos, snap.duration_sec, whc.policy) !=
                         mpvx::is_watch_position_completed(snap.position_sec, snap.duration_sec, whc.policy));
                    if (gen_changed || delta_met || crossed_start || crossed_end) {
                        progress_tracker->last_recorded_gen = snap.load_gen;
                        progress_tracker->last_recorded_pos = snap.position_sec;
                        should_record = true;
                    }
                }
            }
            if (should_record) {
                library->record_playback_progress(
                    snap.canonical_key, snap.position_sec, snap.duration_sec,
                    /*force_flush=*/false, /*key_is_canonical=*/true);
            }
        }
        const double dur = player->duration();
        float progress = dur > 0.0 ? static_cast<float>(std::clamp(pos / dur, 0.0, 1.0)) : 0.0f;
        std::string time_str = mpvx::format_time_readout(pos, dur);

        slint::invoke_from_event_loop([ui_weak, progress, time_str]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_progress(progress);
                ui->set_time_text(slint::SharedString(time_str));
            }
        });
    };

    callbacks.on_duration = [ui_weak, player, refresh_ab_markers, refresh_chapters](double dur) {
        double pos = player->time_pos();
        std::string time_str = mpvx::format_time_readout(pos, dur);

        slint::invoke_from_event_loop([ui_weak, time_str]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_time_text(slint::SharedString(time_str));
            }
        });
        refresh_ab_markers();
        refresh_chapters();
    };

    callbacks.on_media_title = [ui_weak, notify = ports.media_title_changed](const std::string& title) {
        slint::invoke_from_event_loop([ui_weak, title, notify]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_media_title(slint::SharedString(title));
            }
            if (notify) notify(title);
        });
    };

    callbacks.on_volume = [ui_weak](double vol) {
        slint::invoke_from_event_loop([ui_weak, vol]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_volume(static_cast<float>(vol));
            }
        });
    };

    callbacks.on_mute = [ui_weak](bool muted) {
        slint::invoke_from_event_loop([ui_weak, muted]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_is_muted(muted);
            }
        });
    };

#if MPVX_HAS_CLOUD
    // Sidecar subtitles for Drive files (docs/google-drive-spec.md §5.8).
    auto load_drive_sidecars = [cloud, player, active_media_path, config_store]() {
        slint::invoke_from_event_loop([cloud, player, active_media_path, config_store]() {
            const std::string path = *active_media_path;
            if (!path.starts_with("gdrive://") || config_store->config().subtitles.auto_load == mpvx::SubAuto::No) return;
            cloud->find_sidecar_subtitles(path, [player](mpvx::cloud::Result<std::vector<std::string>> r) {
                if (!r) return;
                for (const auto& uri : *r) (void)player->add_subtitle_file(uri, /*select=*/false);
            });
        });
    };
#else
    auto load_drive_sidecars = []() {};
#endif
    // A failed open (mpv END_FILE with an error): the Drive layer knows the precise reason (§5.6).
    callbacks.on_error = [settings_weak, active_media_path, ui_weak, player, mini
#if MPVX_HAS_CLOUD
                          , cloud
#endif
    ](const std::string& err) {
        slint::invoke_from_event_loop([=]() {
            std::string msg = std::format("Couldn't open this file ({}).", err);
#if MPVX_HAS_CLOUD
            const std::string path = *active_media_path;
            if (path.starts_with("gdrive://")) {
                if (auto e = cloud->last_stream_error(path)) {
                    msg = e->message;
                    if (e->code == mpvx::cloud::ErrorCode::AbusiveFile) {
                        if (auto u = mpvx::parse_cloud_uri(path)) cloud->acknowledge_abuse(u->id);
                        msg += " Open it again to play it anyway.";
                    }
                }
            }
#endif
            if (auto s = settings_weak.lock()) s->show_notice(msg);
            // Nothing left to watch: back to the library instead of a blank player (the toast
            // says why). A file started since then is opening, so it stays put.
            if (auto ui = ui_weak.lock(); ui && (*ui)->get_view_mode() == AppViewMode::Player &&
                                          !player->is_file_loaded() && !player->is_opening()) {
                mini->enter_picker();
            }
        });
    };

    callbacks.on_file_loaded = [ui_weak, renderer, load_drive_sidecars](const std::string& /*file*/) {
        load_drive_sidecars();
        // Loading a file ends the previous one (END_FILE -> Idle -> suspend_output()), so
        // frame delivery must resume for every newly loaded file. video-out-params alone is
        // not enough: mpv deduplicates property changes, so a next file with the same
        // display size may produce no video-size event at all and output would stay
        // suspended (stuck last frame, "mpv_render_context_render() not being called").
        // FILE_LOADED fires after the old file's clear frame and never on stop, and before
        // the new file's first frame, so anything rendered while suspended is that clear
        // frame: drop it instead of re-rendering it (a black flash before the new file).
        renderer->resume_output(mpvx::app::VideoOutput::ResumeFrom::NextFrame);
        slint::invoke_from_event_loop([ui_weak]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_has_video(true);
            }
        });
    };

    callbacks.on_tracks_changed = [ui_weak, mini](const std::vector<mpvx::MediaTrack>& tracks) {
        slint::invoke_from_event_loop([ui_weak, mini, tracks]() {
            auto ui_opt = ui_weak.lock();
            if (!ui_opt) return;
            auto ui = *ui_opt;
            mini->on_tracks(tracks);

            std::vector<TrackItem> sub_items;
            std::vector<TrackItem> audio_items;
            bool subs_enabled = false;
            int active_sub_idx = -1;

            for (const auto& t : tracks) {
                TrackItem item{
                    t.id,
                    slint::SharedString(t.display_label()),
                    slint::SharedString(t.lang),
                    slint::SharedString(t.codec),
                    t.selected
                };
                if (t.type == "sub") {
                    if (t.selected) {
                        subs_enabled = true;
                        active_sub_idx = static_cast<int>(sub_items.size());
                    }
                    sub_items.push_back(std::move(item));
                } else if (t.type == "audio") {
                    audio_items.push_back(std::move(item));
                }
            }

            ui->set_subtitle_tracks(std::make_shared<slint::VectorModel<TrackItem>>(std::move(sub_items)));
            ui->set_audio_tracks(std::make_shared<slint::VectorModel<TrackItem>>(std::move(audio_items)));
            ui->set_has_subtitles_enabled(subs_enabled);
            ui->set_active_subtitle_index(active_sub_idx);
        });
    };

    callbacks.on_chapters_changed = [refresh_chapters](const std::vector<mpvx::Chapter>&) {
        refresh_chapters();
    };

    callbacks.on_chapter_changed = [refresh_chapters](int) {
        refresh_chapters();
    };

    callbacks.on_ab_loop_changed = [refresh_ab_markers](mpvx::AbLoopState, std::optional<double>, std::optional<double>) {
        refresh_ab_markers();
    };

    callbacks.on_loop_mode_changed = [ui_weak, sync_queue_ui](mpvx::LoopMode mode) {
        slint::invoke_from_event_loop([ui_weak, mode, sync_queue_ui]() {
            if (auto ui_opt = ui_weak.lock()) {
                (*ui_opt)->set_loop_mode(mpvx::enum_cast<::LoopMode>(mode));
            }
            (*sync_queue_ui)();  // Loop queue changes whether Next wraps (§3.5)
        });
    };

    // End of the current file (§3.3, watch-history spec §3.3, §4.3, §6.5). Authoritative EOF
    // completion runs before EndHudController::on_eof() so autoplay delay==0 never races it.
    callbacks.on_eof_reached = [ui_weak, player, library, end_hud]() {
        const auto snap = player->progress_snapshot();
        if (snap.can_record) {
            library->record_playback_completed(snap.path, snap.duration_sec, snap.canonical_key);
        }
        slint::invoke_from_event_loop([ui_weak, player, library, end_hud]() {
            if (auto ui_opt = ui_weak.lock(); ui_opt && (*ui_opt)->get_view_mode() == AppViewMode::Picker) {
                library->request_refresh();
            }
            if (!player->is_file_loaded() || player->is_opening()) return;
            end_hud->on_eof();
        });
    };

    callbacks.on_speed_changed = [ui_weak](double speed) {
        slint::invoke_from_event_loop([ui_weak, speed]() {
            if (auto ui_opt = ui_weak.lock()) {
                (*ui_opt)->set_playback_speed(static_cast<float>(speed));
            }
        });
    };

    callbacks.on_video_size = [renderer, mini, aspect_hook = ports.video_aspect_changed](mpvx::VideoDisplaySize size) {
        if (size.valid()) {
            renderer->resume_output(); // video (re)configured, e.g. after a track change
        }
        slint::invoke_from_event_loop([mini, size, aspect_hook]() {
            mini->set_video_size(size);
            if (aspect_hook) aspect_hook(size.valid() ? size.aspect() : 0.0);
        });
    };
    // Touch gestures (spec §8.3). Long press: 2x speed while held, then the previous speed.
    auto held_speed = std::make_shared<std::optional<double>>();
    main_window->on_speed_hold([player, held_speed](bool on) {
        if (on && !*held_speed) {
            *held_speed = player->speed();
            (void)player->set_speed(2.0);
        } else if (!on && *held_speed) {
            (void)player->set_speed(**held_speed);
            held_speed->reset();
        }
    });
    main_window->on_video_zoom_changed([player](float zoom) {
        (void)player->set_property_async("video-zoom", std::format("{:.3f}", zoom));
    });
    main_window->on_brightness_delta([hook = ports.adjust_brightness](float delta) {
        if (hook) hook(delta);
    });
    // Background audio (spec §5.4): the setting, or the headphones button while it is off.
    {
        const bool background_audio = config_store->config().playback.background_audio;
        main_window->set_background_audio_button(ports.play_audio_in_background && !background_audio);
        if (ports.background_audio_changed) ports.background_audio_changed(background_audio);
        main_window->on_background_audio_clicked([player, hook = ports.play_audio_in_background]() {
            if (!hook) return;
            // "Play just the audio": a paused video starts playing as it goes to the background.
            if (player->state() == mpvx::PlaybackState::Paused) (void)player->toggle_pause();
            hook();
        });
    }
    if (ports.player_view_changed) {
        main_window->on_view_mode_changed([hook = ports.player_view_changed](AppViewMode mode) {
            hook(mode == AppViewMode::Player);
        });
    }

    player->set_callbacks(std::move(callbacks));

    // --- Bind UI Callbacks -> Player & Window Actions ---
    main_window->on_play_pause_clicked([player, ui_weak]() {
        if (player->state() == mpvx::PlaybackState::Idle) {
            if (auto ui_opt = ui_weak.lock()) {
                (*ui_opt)->set_active_popover(ActivePopover::OpenUrlModal);
            }
            return;
        }
        (void)player->toggle_pause();
    });

    main_window->on_stop_clicked([player, renderer, library, ui_weak, flush_progress_and_frame]() {
        // Flush progress and capture the last rendered frame before suspend_output()/stop() clear them.
        flush_progress_and_frame(true);
        // Suspend before stopping: libmpv renders a black clear frame right after `stop`,
        // which would otherwise set has-video back to true.
        renderer->suspend_output();
        (void)player->stop();
        if (auto ui_opt = ui_weak.lock()) {
            auto ui = *ui_opt;
            ui->set_is_playing(false);
            ui->set_has_video(false);
            ui->set_is_buffering(false);
            ui->set_progress(0.0f);
            ui->set_time_text(slint::SharedString("0:00 | 0:00"));
            ui->set_media_title(slint::SharedString(""));
            if (ui->get_view_mode() == AppViewMode::Picker) {
                library->request_refresh();
            }
        }
    });

    main_window->on_seek_requested([player, ui_weak, end_hud](float fraction) {
        end_hud->reset();  // seeking leaves the end (§4.3)
        double dur = player->duration();
        if (dur > 0.0) {
            float clamped = std::clamp(fraction, 0.0f, 1.0f);
            double target = static_cast<double>(clamped) * dur;
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_is_buffering(true);
                ui->set_progress(clamped);
                ui->set_time_text(slint::SharedString(mpvx::format_time_readout(target, dur)));
            }
            (void)player->seek(target, true);
        }
    });

    main_window->on_relative_seek_requested([player, end_hud](float delta_secs) {
        end_hud->reset();
        (void)player->seek_relative(static_cast<double>(delta_secs));
    });

    main_window->on_volume_changed([player](float vol) {
        (void)player->set_volume(static_cast<double>(vol));
    });

    main_window->on_mute_toggled([player]() {
        (void)player->set_mute(!player->is_muted());
    });

    main_window->on_ab_loop_cycled([player]() {
        (void)player->cycle_ab_loop();
    });

    main_window->on_ab_loop_cleared([player]() {
        (void)player->clear_ab_loop();
    });

    main_window->on_loop_mode_cycled([player]() {
        mpvx::LoopMode next = mpvx::LoopMode::Off;
        switch (player->loop_mode()) {
            case mpvx::LoopMode::Off:
                next = mpvx::LoopMode::File;
                break;
            case mpvx::LoopMode::File:
                next = mpvx::LoopMode::Playlist;
                break;
            case mpvx::LoopMode::Playlist:
                next = mpvx::LoopMode::Off;
                break;
        }
        (void)player->set_loop_mode(next);
    });

    main_window->on_subtitle_track_selected([player](int sid) {
        (void)player->set_subtitle_track(sid);
    });

    main_window->on_load_external_subtitle_clicked([player, library, active_media_path, settings_weak, no_picker_hint]() {
        // Subtitles usually sit next to the video, so start the picker in its folder.
        mpvx::DialogRequest request{
            .title = "Select External Subtitle File",
            .directory = false,
            .start_dir = mpvx::picker_start_dir_for(*active_media_path),
            .filters = mpvx::subtitle_file_filters(),
        };
        library->open_media_file_dialog(std::move(request), [player, settings_weak, no_picker_hint](mpvx::DialogResult result) {
                if (result.status == mpvx::DialogStatus::Unavailable) {
                    show_no_picker_toast(settings_weak, no_picker_hint);
                    return;
                }
                if (result.status != mpvx::DialogStatus::Selected) {
                    return;
                }
                slint::invoke_from_event_loop([player, path = std::move(result.path)]() {
                    (void)player->add_subtitle_file(path);
                });
            });
    });

    main_window->on_audio_track_selected([player](int aid) {
        (void)player->set_audio_track(aid);
    });

    main_window->on_chapter_selected([player](int index) {
        (void)player->set_chapter(index);
    });

    main_window->on_speed_changed([player](float speed) {
        (void)player->set_speed(static_cast<double>(speed));
    });

    main_window->on_hwdec_changed([player](slint::SharedString mode) {
        (void)player->set_hwdec(std::string_view(mode));
    });

    main_window->on_aspect_changed([player](slint::SharedString aspect) {
        (void)player->set_aspect_override(std::string_view(aspect));
    });

    // Every "play this" entry point goes through here (GUI thread). Opening can take seconds
    // (Drive, URLs), so the HUD is reset first: nothing of the previous file (title, time,
    // progress) is shown or saved while the new one opens. `resume` continues an in-progress
    // history entry when the Resume setting allows it.
    //
    // Watch queue (docs/playlists-queue-spec.md §3.1, §7.4): `queue` replaces the queue (a
    // provisional queue of one is completed by the library, §3.1.1); without it the queue is
    // kept (Next/Previous/Autoplay). `keep_surface` keeps the mini tile a tile (§3.7, R2).
    struct StartOptions {
        bool resume = true;
        std::optional<mpvx::app::QueueRequest> queue;
        bool keep_surface = false;
    };
    auto start_playback = [player, library, ui_weak, mini, active_media_path, config_store, picker_ui, queue,
                           sync_queue_ui, end_hud, flush_progress_and_frame](const std::string& target, StartOptions opts) {
        MPVX_ASSERT_GUI_THREAD();
        if (target.empty()) return;

        // Clicking the video already playing in the Mini Player expands it instead of reloading
        // and re-buffering (watch-history spec §4.5, G6).
        const auto cur_snap = player->progress_snapshot();
        const std::string target_key = mpvx::history_key_for(target);
        if (!opts.keep_surface && (player->is_file_loaded() || player->is_opening()) &&
            !target_key.empty() && target_key == cur_snap.canonical_key) {
            if (opts.resume) {
                mini->expand();
                (void)player->play();
            } else {
                mini->expand();
                end_hud->reset();
                (void)player->seek(0.0, true);
                (void)player->play();
            }
            return;
        }

        end_hud->reset();
        if (opts.queue) {
            auto& req = *opts.queue;
            const bool provisional = req.resolve.has_value();
            const uint64_t gen = queue->replace(req.source, std::move(req.items), req.start, provisional);
            if (provisional) {
                library->resolve_queue(std::move(*req.resolve), [queue, sync_queue_ui, gen](mpvx::QueueResolution r) {
                    slint::invoke_from_event_loop([queue, sync_queue_ui, gen, r = std::move(r)]() mutable {
                        std::optional<mpvx::QueueSource> src;
                        if (queue->source().name.empty()) src = mpvx::QueueSource{queue->source().kind, r.folder, r.folder_name};
                        if (queue->resolve(gen, std::move(r.items), std::move(src))) (*sync_queue_ui)();
                    });
                });
            }
        }
        if (!opts.keep_surface) mini->leave_for_load(); // from the tile, the morph starts at the tile (§3.3)
        flush_progress_and_frame(true);
        if (opts.keep_surface) {
            if (!target_key.empty() && target_key != cur_snap.canonical_key) {
                picker_ui->unpin_hero();
            }
            if (auto ui_opt = ui_weak.lock(); ui_opt && (*ui_opt)->get_view_mode() == AppViewMode::Picker) {
                library->request_refresh();
            }
        }
        *active_media_path = target;

        player->clear_pending_resume();
        const auto& pcfg = config_store->config().playback;
        if (opts.resume && pcfg.resume) {
            const auto whc = library->watch_history_config();
            if (auto entry = library->get_watch_entry(target); entry.has_value() && entry->is_in_progress(whc.policy)) {
                const double resume_sec = entry->effective_resume_position(
                    static_cast<double>(pcfg.resume_rewind_s), whc.policy);
                if (resume_sec > 0.0) {
                    std::println(stderr, "[mpvx] resuming at {:.1f} s", resume_sec);
                    player->set_pending_resume(resume_sec);
                }
            }
        }

        // Shown until mpv reports media-title: the library's title when the video is on screen,
        // the queue's title for a queue move, else the file name. A Drive URI only holds an id,
        // so it waits for the real name.
        std::string title;
        if (auto t = picker_ui->title_for_path(target)) {
            title = std::move(*t);
        } else if (const auto* cur = queue->current(); cur && cur->path == target && !cur->title.empty()) {
            title = cur->title;
        } else if (target.starts_with("gdrive://")) {
            title.clear();
        } else if (target.find("://") != std::string::npos) {
            title = target;
        } else {
            title = mpvx::normalize_video_title(std::filesystem::path(target).filename().string());
        }

        std::println("[mpvx] Loading media: {}", target);
        if (auto ui_opt = ui_weak.lock()) {
            auto ui = *ui_opt;
            if (std::abs(ui->get_video_zoom()) > 0.0f) {
                // A pinch zoom (spec §8.3) belongs to the video it was made on.
                ui->set_video_zoom(0.0f);
                (void)player->set_property_async("video-zoom", "0");
            }
            ui->set_media_title(slint::SharedString(title));
            ui->set_progress(0.0f);
            ui->set_time_text(slint::SharedString(mpvx::format_time_readout(0.0, 0.0)));
            if (!opts.keep_surface) {
                ui->set_view_mode(AppViewMode::Player);
                ui->set_hud_visible(true);
                ui->set_pointer_idle_ms(0);
            }
        }
        (void)player->load_file(target);
        (void)player->play();
        (*sync_queue_ui)();
    };

    // Next / Previous through the queue (§3.2). A URL mpv expanded itself keeps mpv's playlist
    // (§3.6). At the first entry Previous restarts the video; at the end Next does nothing
    // unless the queue loops (§3.5).
    *queue_step = [queue, player, queue_wraps, start_playback, end_hud](int dir) {
        MPVX_ASSERT_GUI_THREAD();
        if (player->playlist_count() > 1) {
            (void)(dir > 0 ? player->playlist_next() : player->playlist_prev());
            return;
        }
        const mpvx::QueueItem* item = dir > 0 ? queue->advance(queue_wraps()) : queue->back();
        if (item == nullptr) {
            if (dir < 0 && player->is_file_loaded()) {
                end_hud->reset();
                (void)player->seek(0.0, true);
            }
            return;
        }
        const std::string target = item->path;  // start_playback must not see the queue move under it
        start_playback(target, StartOptions{.resume = true, .queue = std::nullopt, .keep_surface = true});
    };
    main_window->on_prev_clicked([queue_step]() { (*queue_step)(-1); });
    main_window->on_next_clicked([queue_step]() { (*queue_step)(+1); });

    // End-of-video HUD actions (§4.3).
    main_window->on_end_hud_library([mini]() { mini->enter_picker(); });  // the video stays loaded
    main_window->on_end_hud_play_next([end_hud]() { end_hud->play_next_now(); });
    main_window->on_end_hud_replay([player, end_hud]() {
        end_hud->reset();
        (void)player->play();  // at the end, play() restarts from 0:00
    });
    main_window->on_autoplay_toggled([set_autoplay](bool on) { set_autoplay(on); });

    // Up Next: see, jump through and edit the queue (docs/playlists-queue-spec.md §3.9).
    *queue_ui = mpvx::app::QueueController::install(
        main_window, queue,
        mpvx::app::QueueController::Hooks{
            .play_entry =
                [start_playback](const std::string& path) {
                    start_playback(path, StartOptions{.resume = true, .queue = std::nullopt, .keep_surface = true});
                },
            .play_new =
                [start_playback, picker_ui](const std::string& path, const std::string& section) {
                    start_playback(path, StartOptions{.resume = true, .queue = picker_ui->queue_for_click(section, path)});
                },
            .title_for =
                [picker_ui](std::string_view path) {
                    if (auto info = picker_ui->video_info(path)) return info->title;
                    return mpvx::normalize_video_title(std::filesystem::path(path).filename().string());
                },
            .notice =
                [settings_weak](std::string text) {
                    if (auto s = settings_weak.lock()) s->show_notice(std::move(text));
                },
            .queue_edited = [sync_queue_ui]() { (*sync_queue_ui)(); },
            .loop_on = queue_wraps,
        });

    // Playlists (docs/playlists-queue-spec.md §5): popover, Quick add, sidebar, playlist views.
    *playlists_ui = mpvx::app::PlaylistController::install(
        main_window, playlist_store,
        mpvx::app::PlaylistController::Hooks{
            .describe =
                [active_media_path, picker_ui, queue, player, ui_weak](std::string_view path_in)
                    -> std::optional<mpvx::app::VideoRef> {
                    const std::string path = path_in.empty() ? *active_media_path : std::string(path_in);
                    if (path.empty()) return std::nullopt;
                    mpvx::app::VideoRef v;
                    v.path = path;
                    v.key = mpvx::LibraryService::history_key_for(path);
                    if (auto info = picker_ui->video_info(path)) {
                        v.title = info->title;
                        v.duration_sec = info->duration_sec;
                        if (info->size != static_cast<uint64_t>(-1)) v.size = info->size;
                    }
                    const auto* cur = queue->current();
                    const bool is_current = cur && cur->path == path;
                    if (v.title.empty() && is_current) v.title = cur->title;
                    const bool playing = path == *active_media_path;
                    if (v.title.empty() && playing) {
                        if (auto ui = ui_weak.lock()) v.title = std::string((*ui)->get_media_title());
                    }
                    if (playing && v.duration_sec <= 0.0 && player->is_file_loaded()) v.duration_sec = player->duration();
                    const bool local = !path.empty() && path.front() == '/';
                    if (v.title.empty()) {
                        v.title = local ? mpvx::normalize_video_title(std::filesystem::path(path).filename().string()) : path;
                    }
                    if (local) {
                        v.folder_name = std::filesystem::path(path).parent_path().filename().string();
                        std::error_code ec;
                        if (v.size == 0) {
                            if (const auto sz = std::filesystem::file_size(path, ec); !ec) v.size = sz;
                        }
                    } else if (is_current && (queue->source().kind == mpvx::QueueSourceKind::Folder ||
                                              queue->source().kind == mpvx::QueueSourceKind::Shelf)) {
                        v.folder_name = queue->source().name;
                    }
                    return v;
                },
            .toast =
                [settings_weak](std::string text, std::string action, std::function<void()> fn) {
                    if (auto s = settings_weak.lock()) {
                        s->show_action_toast(std::move(text), std::move(action), std::move(fn),
                                             mpvx::app::PlaylistController::kUndoToast);
                    }
                },
            .notice =
                [settings_weak](std::string text) {
                    if (auto s = settings_weak.lock()) s->show_notice(std::move(text));
                },
            .queue_items = [queue]() { return std::vector<mpvx::QueueItem>(queue->items().begin(), queue->items().end()); },
            .queue_source = [queue]() { return queue->source(); },
            .key_for = [](std::string_view p) { return mpvx::LibraryService::history_key_for(p); },
            .show_playlist = [library](const std::string& id) { library->navigate(mpvx::LibraryNavKind::Playlist, id); },
            .go_home = [library]() { library->navigate(mpvx::LibraryNavKind::Home); },
            .play_view =
                [picker_ui, start_playback]() {
                    if (auto e = picker_ui->first_playable_entry()) {
                        start_playback(e->first,
                                       StartOptions{.resume = true, .queue = picker_ui->queue_for_click(e->second, e->first)});
                    }
                },
            .viewed_playlist = [picker_ui]() { return picker_ui->viewed_playlist(); },
            .refresh_view = [library]() { library->request_refresh(); },
        });
    playlist_store->set_on_changed([weak = std::weak_ptr(*playlists_ui)]() {
        if (auto c = weak.lock()) c->on_store_changed();
    });

    // Plays a gdrive:// file (transfers popover, Drive links).
    // Its folder follows it in the queue when the Drive index knows the folder (§3.1).
    *play_uri = [start_playback](const std::string& target) {
        start_playback(target, StartOptions{.resume = true, .queue = mpvx::app::sibling_queue(target, {})});
    };

    main_window->on_open_url_submitted([start_playback, cloud_controller, settings_weak](slint::SharedString url) {
        std::string target(url);
        while (!target.empty() && (target.back() == ' ' || target.back() == '\n')) target.pop_back();
        while (!target.empty() && target.front() == ' ') target.erase(0, 1);
        if (target.empty()) return;
        // Drive share links resolve to gdrive:// through a connected account (§5.7).
        if (cloud_controller->open_drive_link(target, [settings_weak](std::string message) {
                if (auto s = settings_weak.lock()) s->show_notice(std::move(message));
            })) {
            return;
        }
        start_playback(target, StartOptions{.resume = true, .queue = mpvx::app::lone_queue(target, {})});
    });

    main_window->on_open_file_clicked([start_playback, library, ui_weak]() {
        mpvx::DialogRequest request{
            .title = "Open Media File", .directory = false, .start_dir = {}, .filters = mpvx::video_file_filters()};
        library->open_media_file_dialog(std::move(request), [start_playback, ui_weak](mpvx::DialogResult result) {
            if (result.status == mpvx::DialogStatus::Cancelled) {
                return;
            }
            if (result.status == mpvx::DialogStatus::Selected) {
                slint::invoke_from_event_loop([start_playback, path = std::move(result.path)]() {
                    // The file's folder becomes the queue, in natural name order (§3.1).
                    start_playback(path, StartOptions{.resume = true, .queue = mpvx::app::sibling_queue(path, {})});
                });
            } else {
                slint::invoke_from_event_loop([ui_weak]() {
                    if (auto ui_opt = ui_weak.lock()) {
                        (*ui_opt)->set_active_popover(ActivePopover::OpenUrlModal);
                    }
                });
            }
        });
    });

    // --- Video Picker Callbacks ---
    main_window->on_picker_nav_selected([library](PickerNavKind kind, slint::SharedString path) {
        library->navigate(mpvx::enum_cast<mpvx::LibraryNavKind>(kind), std::string(path));
    });

    main_window->on_picker_folder_toggled([library](slint::SharedString path) {
        library->toggle_folder_expanded(std::string(path));
    });

    main_window->on_picker_breadcrumb_clicked([library, picker_ui](int idx) {
        if (auto p = picker_ui->breadcrumb_path_at(idx)) {
            // Crumb 0 is always Home: the single root, or "Library" with several roots.
            if (idx == 0 || p->empty()) {
                library->navigate(mpvx::LibraryNavKind::Home);
            } else if (p->starts_with(mpvx::kPlaylistCrumbPrefix)) {
                library->navigate(mpvx::LibraryNavKind::Playlist, p->substr(mpvx::kPlaylistCrumbPrefix.size()));
            } else {
                library->navigate(mpvx::LibraryNavKind::Folder, std::move(*p));
            }
        }
    });

    main_window->on_picker_navigate_up([library]() {
        library->navigate_up();
    });

    main_window->on_picker_video_clicked([start_playback, picker_ui, settings_weak](slint::SharedString path, bool resume,
                                                                                    slint::SharedString section) {
        const std::string p(path);
        // An unavailable playlist entry explains itself instead of playing (§5.6).
        if (auto info = picker_ui->video_info(p); info && info->unavailable) {
            if (auto s = settings_weak.lock()) s->show_notice("Unavailable: " + info->unavailable_reason);
            return;
        }
        start_playback(p, StartOptions{.resume = resume, .queue = picker_ui->queue_for_click(std::string_view(section), p)});
    });

    main_window->on_picker_mark_watched([library, picker_ui](slint::SharedString path, bool watched) {
        picker_ui->unpin_hero_if_path(std::string_view(path));
        library->mark_watched(std::string_view(path), watched);
    });

    main_window->on_picker_reveal_in_file_manager([library](slint::SharedString path) {
        library->reveal_in_file_manager(std::string_view(path));
    });

    main_window->on_picker_request_thumbnail([library](slint::SharedString id_hex, slint::SharedString path) {
        library->request_thumbnail(std::string_view(id_hex), std::string_view(path));
    });

    main_window->on_picker_grid_columns_changed([picker_ui](int cols) {
        picker_ui->set_grid_columns(cols);
    });
    // Keyboard focus in the library (glass spec §11).
    main_window->on_picker_focus_move([picker_ui](int dir) { picker_ui->focus_move(dir); });
    main_window->on_picker_focus_activate([picker_ui]() { picker_ui->focus_activate(); });
    main_window->on_picker_focus_hero([picker_ui]() { picker_ui->focus_hero(); });
    main_window->on_picker_shelf_first_visible_changed([picker_ui](slint::SharedString key, int idx) {
        picker_ui->set_shelf_first_visible(std::string(key), idx);
    });

    main_window->on_picker_search_changed([library, picker_ui](slint::SharedString query) {
        picker_ui->clear_focus();
        library->set_search_query(std::string(query));
    });

    main_window->on_picker_sort_changed([library, picker_ui](PickerSortMode mode) {
        picker_ui->clear_focus();
        library->set_sort_mode(mpvx::enum_cast<mpvx::LibrarySortMode>(mode));
    });

    main_window->on_picker_open_external_folder([library, settings_weak, no_picker_hint]() {
        library->open_external_folder_dialog([library, settings_weak, no_picker_hint](mpvx::DialogResult result) {
            if (result.status == mpvx::DialogStatus::Unavailable) {
                show_no_picker_toast(settings_weak, no_picker_hint);
                return;
            }
            if (result.status != mpvx::DialogStatus::Selected) return;
            slint::invoke_from_event_loop([library, dir = std::move(result.path)]() {
                library->navigate(mpvx::LibraryNavKind::Folder, dir);
            });
        });
    });

    // --- Mini Player (docs/mini-player-ui-spec.md) ---
    // Playback no longer pauses when the library opens; it continues in the mini player.
    main_window->on_return_to_picker_clicked([mini, picker_ui]() {
        picker_ui->start_home_visit();  // before enter_picker()'s refresh publishes
        mini->enter_picker();
    });
    main_window->on_return_to_player_clicked([mini]() { mini->expand(); });
    main_window->on_mini_expand_clicked([mini]() { mini->expand(); });
    main_window->on_mini_minimize_clicked([mini]() { mini->minimize(); });
    main_window->on_mini_restore_clicked([mini](bool resume) { mini->restore(resume); });
    main_window->on_mini_geometry_changed([mini]() { mini->on_mini_geometry_changed(); });
    main_window->on_mini_fps_cap_changed([mini](bool enabled) { mini->set_fps_cap(enabled); });

    // Frameless Window Management
    main_window->on_minimize_clicked([ui_weak]() {
        if (auto ui_opt = ui_weak.lock()) {
            (*ui_opt)->window().set_minimized(true);
        }
    });

    main_window->on_maximize_toggled([ui_weak]() {
        if (auto ui_opt = ui_weak.lock()) {
            auto ui = *ui_opt;
            bool next = !ui->window().is_maximized();
            ui->window().set_maximized(next);
            ui->set_is_maximized(next);
        }
    });

    main_window->on_fullscreen_toggled([ui_weak]() {
        if (auto ui_opt = ui_weak.lock()) {
            auto ui = *ui_opt;
            bool next = !ui->window().is_fullscreen();
            ui->window().set_fullscreen(next);
            ui->set_is_fullscreen(next);
        }
    });

    main_window->on_close_clicked([]() {
        slint::quit_event_loop();
    });

    main_window->on_window_drag_requested([ui_weak](float dx, float dy) {
        if (auto ui_opt = ui_weak.lock()) {
            auto& win = (*ui_opt)->window();
            if (win.is_maximized() || win.is_fullscreen()) return;
            float scale = win.scale_factor();
            auto pos = win.position();
            win.set_position(slint::PhysicalPosition({
                pos.x + static_cast<int>(std::lround(dx * scale)),
                pos.y + static_cast<int>(std::lround(dy * scale))
            }));
        }
    });

    // The Slint callback reports logical pixels; the controller reads the window's physical
    // size directly so HiDPI output is rendered at native resolution.
    main_window->on_viewport_resized([mini](int /*logical_w*/, int /*logical_h*/) {
        mini->on_window_resized();
    });

    // Opens a target handed over by the platform (CLI argument, VIEW/SEND intent). History is
    // keyed by absolute path (what the library scans), so `mpvx ./ep1.mkv` resumes and records
    // progress like a picker click does. Playback waits for the video output (GL: the first
    // render context, spec §5.3.4).
    auto open_external = [start_playback, renderer](std::string arg) {
        if (arg.empty()) return;
        if (arg.find("://") == std::string::npos) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(arg, ec)) {
                if (std::string canon = mpvx::canonicalize_local_path(arg); !canon.empty()) {
                    arg = std::move(canon);
                }
            }
        }
        renderer->when_ready([start_playback, arg = std::move(arg)]() {
            start_playback(arg, StartOptions{.resume = true, .queue = mpvx::app::sibling_queue(arg, {})});
        });
    };
    if (!args.open_target.empty()) {
        open_external(args.open_target);
    } else {
        main_window->set_view_mode(AppViewMode::Picker);
    }

    // Platform lifecycle (spec §5.2). Process death runs no destructors, so whatever only lives
    // in memory goes to disk when the app leaves the foreground.
    auto write_state_now = [ui_weak, player, library, state_path, initial_state, renderer_boot, config_persistence, playlist_store]() {
        auto ui = ui_weak.lock();
        if (!ui) return;
        config_persistence->flush();
        playlist_store->flush();
        mpvx::State st = mpvx::app::capture_state(**ui, *player, initial_state);
        if (renderer_boot) st.renderer = renderer_boot->state();
        library->write_file(state_path, mpvx::serialize_state(st));
    };
    if (ports.on_ready) {
        mpvx::app::AppControl control;
        control.open = open_external;
        control.app_paused = [player, flush_progress_and_frame](bool keep_playing) {
            const auto snap = player->progress_snapshot();
            std::println(stderr, "[mpvx] app paused (keep playing: {}): progress {:.1f}/{:.1f} s{}", keep_playing,
                         snap.position_sec, snap.duration_sec, snap.can_record ? "" : " (not recordable)");
            flush_progress_and_frame(true);
            if (!keep_playing && player->state() == mpvx::PlaybackState::Playing) (void)player->pause();
        };
        control.app_stopped = [player, flush_progress_and_frame, write_state_now](bool keep_playing) {
            std::println(stderr, "[mpvx] app stopped (keep playing: {}): writing progress and state", keep_playing);
            if (!keep_playing && player->state() == mpvx::PlaybackState::Playing) (void)player->pause();
            flush_progress_and_frame(false);
            write_state_now();
        };
        // Halves the demuxer cache (spec §9); mpv applies it to the open file.
        control.trim_memory = [player]() {
            (void)player->set_property_async("demuxer-max-bytes", "32MiB");
            (void)player->set_property_async("demuxer-max-back-bytes", "8MiB");
        };
        control.pip_changed = [ui_weak](bool in_pip) {
            if (auto ui = ui_weak.lock()) {
                (*ui)->set_in_pip(in_pip);
                if (in_pip) (*ui)->set_active_popover(ActivePopover::None);
            }
        };
        control.pause = [player]() {
            if (player->state() == mpvx::PlaybackState::Playing) (void)player->pause();
        };
        control.toggle_pause = [player]() {
            if (player->state() != mpvx::PlaybackState::Idle) (void)player->toggle_pause();
        };
        control.default_root_changed = [library, config_store, ui_weak]() {
            library->set_roots(config_store->config().library.roots);
            if (auto ui = ui_weak.lock()) (*ui)->set_library_root_missing(library->all_roots_missing());
        };
        ports.on_ready(std::move(control));
    }

#if MPVX_DEBUG_SWITCHES
    // Debug-only visual check (docs/glass-visual-language-ui-spec.md §17): writes a PPM of the
    // window after MPVX_DEBUG_SNAPSHOT_MS (default 3000), then quits if MPVX_DEBUG_SNAPSHOT_QUIT.
    // MPVX_DEBUG_RETURN_MS: return to the library after N ms (shows the mini player when a
    // video was passed on the command line). Android: debug.mpvx.debug_* properties (§5.6).
    using mpvx::platform::debug_flag;
    if (const auto settings_page = debug_flag("debug_settings")) {
        // A page name ("library" or "Library", "MiniPlayer"); anything else opens General.
        std::string name = *settings_page;
        if (!name.empty()) name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
        const auto page = mpvx::enum_cast<SettingsCategory>(
            mpvx::enum_from_name<mpvx::SettingsPage>(name).value_or(mpvx::SettingsPage::General));
        slint::Timer::single_shot(std::chrono::milliseconds(1500), [ui_weak, page]() {
            if (auto ui = ui_weak.lock()) (*ui)->invoke_settings_opened(page);
        });
    }
    if (const auto ret_ms = debug_flag("debug_return_ms")) {
        slint::Timer::single_shot(std::chrono::milliseconds(std::atoi(ret_ms->c_str())), [ui_weak]() {
            if (auto ui = ui_weak.lock()) (*ui)->invoke_return_to_picker_clicked();
        });
    }
    if (const auto snap_path = debug_flag("debug_snapshot"); snap_path && !snap_path->empty()) {
        const auto ms_env = debug_flag("debug_snapshot_ms");
        const int ms = ms_env ? std::atoi(ms_env->c_str()) : 3000;
        const bool quit = debug_flag("debug_snapshot_quit").has_value();
        slint::Timer::single_shot(std::chrono::milliseconds(ms), [ui_weak, path = *snap_path, quit]() {
            auto ui = ui_weak.lock();
            if (!ui) return;
            auto snap = (*ui)->window().take_snapshot();
            if (!snap) std::println(stderr, "[mpvx] debug snapshot: take_snapshot() returned nothing");
            if (snap) {
                if (FILE* f = std::fopen(path.c_str(), "wb")) {
                    std::fprintf(f, "P6 %u %u 255\n", snap->width(), snap->height());
                    for (auto p = snap->begin(); p != snap->end(); ++p) {
                        const unsigned char rgb[3]{p->r, p->g, p->b};
                        std::fwrite(rgb, 1, 3, f);
                    }
                    std::fclose(f);
                    std::println(stderr, "[mpvx] debug snapshot: wrote {} ({}x{})", path, snap->width(), snap->height());
                } else {
                    std::println(stderr, "[mpvx] debug snapshot: cannot open {}", path);
                }
            }
            if (quit) (*ui)->hide();
        });
    }
#endif

    std::println("[mpvx] Launching GUI event loop...");
    main_window->run();

    std::println("[mpvx] Window closed, shutting down...");
    flush_progress_and_frame(true);
    // A pending debounce and the remembered state go out before T3's own shutdown flush.
    config_persistence->flush();
    // R14: explicit, because callbacks still hold the store here and its destructor may never run.
    playlist_store->flush();
    mpvx::State final_state = mpvx::app::capture_state(*main_window, *player, initial_state);
    if (renderer_boot) {
        renderer_boot->finish_clean();
        final_state.renderer = renderer_boot->state();
    }
    library->write_file(state_path, mpvx::serialize_state(final_state));
    library->shutdown();
#if MPVX_HAS_CLOUD
    // After the thumbnail extractors (which use gdrive://) and before the player (below).
#endif
    const auto render_stats = renderer->stats();
    std::println("[mpvx] Renderer: {} frames rendered, {} pixel-buffer allocations",
                 render_stats.frames_rendered, render_stats.buffer_allocations);
    renderer->shutdown();
    player->shutdown();
#if MPVX_HAS_CLOUD
    cloud->shutdown();  // every mpv handle that registered gdrive:// is gone now
#endif

    return 0;
}
