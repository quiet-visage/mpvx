#include "app/picker_ui_controller.hpp"

#include "mpvx/media_meta.hpp"
#include "mpvx/reflect.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <functional>
#include <ranges>

namespace mpvx::app {

PickerUiController::PickerUiController(const slint::ComponentHandle<MainWindow>& ui_handle)
    : ui_(ui_handle)
    , folders_model_(std::make_shared<slint::VectorModel<FolderNode>>())
    , breadcrumbs_model_(std::make_shared<slint::VectorModel<slint::SharedString>>())
    , continue_model_(std::make_shared<slint::VectorModel<VideoEntry>>())
    , direct_rows_model_(std::make_shared<slint::VectorModel<VideoGridRow>>())
    , shelves_model_(std::make_shared<slint::VectorModel<ShelfSection>>())
    , hero_model_(std::make_shared<slint::VectorModel<VideoEntry>>())
{
    auto ui = ui_handle;
    ui->set_picker_folders(folders_model_);
    ui->set_picker_breadcrumbs(breadcrumbs_model_);
    ui->set_picker_continue_watching(continue_model_);
    ui->set_picker_direct_video_rows(direct_rows_model_);
    ui->set_picker_shelves(shelves_model_);
    ui->set_picker_hero(hero_model_);
}

void PickerUiController::apply_snapshot(const std::shared_ptr<const mpvx::LibraryViewSnapshot>& snap) {
    if (!snap) return;
    auto locked = ui_.lock();
    if (!locked) return;
    auto& ui = *locked;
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

    ui->set_active_nav_kind(mpvx::enum_cast<PickerNavKind>(snap->nav_kind));
    ui->set_current_folder_path(slint::SharedString(snap->arena.view(snap->current_folder_path)));
    ui->set_picker_scanning(!snap->shelves_complete);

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
    ui->set_picker_breadcrumb_label(slint::SharedString(location));

    // Hero candidate (§9.1): chosen before Continue Watching is filled so the candidate can
    // be left out of it and cell indices stay correct (§14 E6).
    const mpvx::ScannedVideoItem* hero = choose_hero(*snap);
    const uint64_t hero_key = hero ? hero->cache_key : 0;
    const bool hero_changed = (hero_key != hero_key_);
    if (hero_changed) {
        hero_key_ = hero_key;
        hero_still_is_full_ = false;
        ui->set_picker_has_hero_still(false);
        // Instant fallback from an already-loaded thumbnail: no new thumbnail update will
        // arrive for it, so build the cropped still here (§9.2).
        if (auto it = thumbnails_.find(hero_key); hero && it != thumbnails_.end()) {
            if (auto px = it->second.image.to_rgba8(); px && px->width() > 0 && px->height() > 0) {
                ui->set_picker_hero_still(slint::Image(mpvx::make_hero_still(*px, 640, 268)));
                ui->set_picker_has_hero_still(true);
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

    view_clock_ = ++show_clock_;
    for (const auto& [key, cells] : key_to_cells_) {
        if (auto it = thumbnails_.find(key); it != thumbnails_.end()) it->second.last_shown = view_clock_;
    }
    refresh_now_playing();
    rebuild_sections();
    resolve_focus();  // §14 E8: re-resolve by (section, id) after every rebuild
    refresh_on_screen();
}

void PickerUiController::apply_thumbnail_updates(std::vector<mpvx::ThumbnailUpdate> updates) {
    auto locked = ui_.lock();
    if (!locked) return;
    auto& ui = *locked;
    bool offscreen_added = false;
    for (auto& u : updates) {
        if (u.invalidated) {
            thumbnails_.erase(u.cache_key);
            ambient_by_key_.erase(u.cache_key);
            if (u.cache_key == hero_key_) {
                hero_still_is_full_ = false;
                ui->set_picker_has_hero_still(false);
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
        slint::Image bleed_img;
        if (u.has_pixels && u.pixels.width() > 0 && u.pixels.height() > 0) {
            img = slint::Image(u.pixels);
            CachedThumbnail& cached = thumbnails_[u.cache_key];
            cached.image = img;
            // Off screen it counts as older than anything shown since this view was opened; a late
            // result of a view already left as older still.
            const bool in_view = key_to_cells_.contains(u.cache_key);
            const bool on_screen = on_screen_.contains(u.cache_key);
            cached.last_shown = on_screen ? show_clock_ : in_view || view_clock_ == 0 ? view_clock_ : view_clock_ - 1;
            if (!on_screen) offscreen_added = true;
            if (u.has_bleed && u.bleed.width() > 0) {
                bleed_img = slint::Image(u.bleed);
                cached.bleed = bleed_img;
                cached.has_bleed = true;
            }
            // Instant hero fallback: the thumbnail, cropped to 2.39:1, until the full-size
            // still arrives (§9.2).
            if (u.cache_key == hero_key_ && !hero_still_is_full_) {
                ui->set_picker_hero_still(slint::Image(mpvx::make_hero_still(u.pixels, 640, 268)));
                ui->set_picker_has_hero_still(true);
            }
        }
        if (mpvx::ambient_state(u.ambient_rgba) != mpvx::kAmbientNotComputed) {
            ambient_by_key_[u.cache_key] = u.ambient_rgba;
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
    if (offscreen_added) trim_thumbnails(kOffscreenThumbnailCapacity);
    refresh_focused_entry();
    refresh_now_playing();
}

void PickerUiController::set_grid_rows_in_view(int first, int last) {
    if (first == grid_first_row_ && last == grid_last_row_) return;
    grid_first_row_ = first;
    grid_last_row_ = last;
    refresh_on_screen();
}

void PickerUiController::set_shelf_in_view(int index, bool in_view) {
    if (in_view ? shelves_in_view_.insert(index).second : shelves_in_view_.erase(index) > 0) refresh_on_screen();
}

void PickerUiController::refresh_on_screen() {
    if (!last_snapshot_) return;
    const auto& snap = *last_snapshot_;
    ++show_clock_;
    on_screen_.clear();
    std::vector<std::pair<slint::SharedString, slint::SharedString>> missing;  // (id, path)
    auto show = [&](const mpvx::ScannedVideoItem& item) {
        if (!on_screen_.insert(item.cache_key).second) return;
        if (auto it = thumbnails_.find(item.cache_key); it != thumbnails_.end()) {
            it->second.last_shown = show_clock_;
        } else if (!item.unavailable) {
            missing.emplace_back(snap.arena.view(item.id_hex), snap.arena.view(item.path));
        }
    };
    for (const auto& item : snap.continue_watching) show(item);
    if (grid_last_row_ >= grid_first_row_) {
        const auto cols = static_cast<std::size_t>(std::max(1, grid_columns_));
        const auto begin = static_cast<std::size_t>(std::max(0, grid_first_row_ - kGridRowMargin)) * cols;
        const auto end = static_cast<std::size_t>(std::max(0, grid_last_row_ + kGridRowMargin + 1)) * cols;
        for (std::size_t i = begin; i < std::min(end, snap.direct_videos.size()); ++i) show(snap.direct_videos[i]);
    }
    for (const int k : shelves_in_view_) {
        if (k < 0 || static_cast<std::size_t>(k) >= snap.shelves.size()) continue;
        for (const auto& item : snap.shelves[static_cast<std::size_t>(k)].items) show(item);
    }
    // These also back the window's ambient color while their card is scrolled away.
    on_screen_.insert(hero_key_);
    on_screen_.insert(now_playing_key_);
    if (auto e = focused_entry()) {
        if (auto key = mpvx::parse_cache_key_hex(std::string_view(e->id))) on_screen_.insert(*key);
    }

    // Stage 1 of a scan has no shelves yet: their thumbnails would look unused.
    if (snap.shelves_complete) trim_thumbnails(kOffscreenThumbnailCapacity);

    auto locked = ui_.lock();
    if (!locked) return;
    for (const auto& [id, path] : missing) (*locked)->invoke_picker_request_thumbnail(id, path);
}

void PickerUiController::trim_thumbnails(std::size_t keep_offscreen) {
    std::vector<std::pair<uint64_t, uint64_t>> offscreen;  // (last_shown, key)
    for (const auto& [key, t] : thumbnails_) {
        if (!on_screen_.contains(key)) offscreen.emplace_back(t.last_shown, key);
    }
    if (offscreen.size() <= keep_offscreen) return;
    const auto keep_end = offscreen.begin() + static_cast<std::ptrdiff_t>(keep_offscreen);
    std::ranges::nth_element(offscreen, keep_end, std::greater{});
    for (auto it = keep_end; it != offscreen.end(); ++it) {
        thumbnails_.erase(it->second);
        const auto cells = key_to_cells_.find(it->second);
        if (cells == key_to_cells_.end()) continue;
        for (const auto& cell : cells->second) {
            if (cell.row_index >= cell.model->row_count()) continue;
            auto entry = cell.model->row_data(cell.row_index);
            if (!entry || !entry->has_thumbnail) continue;
            entry->thumbnail = {};
            entry->has_thumbnail = false;
            entry->bleed = {};
            entry->has_bleed = false;
            cell.model->set_row_data(cell.row_index, *entry);
        }
    }
}

void PickerUiController::unpin_hero() {
    hero_pinned_key_ = 0;
    hero_pinned_from_cw_ = false;
}

void PickerUiController::unpin_hero_if_path(std::string_view path) {
    if (hero_pinned_key_ == 0 || path.empty()) return;
    if (hero_model_->row_count() > 0) {
        if (auto h = hero_model_->row_data(0);
            h && (std::string_view(h->path) == path ||
                  mpvx::history_key_for(std::string_view(h->path)) == mpvx::history_key_for(path))) {
            unpin_hero();
        }
    }
}

void PickerUiController::invalidate_hero() {
    hero_key_ = 0;
    hero_still_is_full_ = false;
}

void PickerUiController::apply_hero_still(uint64_t cache_key, slint::SharedPixelBuffer<slint::Rgba8Pixel> pixels) {
    if (cache_key != hero_key_ || pixels.width() == 0) return;
    auto locked = ui_.lock();
    if (!locked) return;
    auto& ui = *locked;
    hero_still_is_full_ = true;
    ui->set_picker_hero_still(slint::Image(pixels));
    ui->set_picker_has_hero_still(true);
}

void PickerUiController::set_grid_columns(int cols) {
    const int clamped = std::clamp(cols, 1, 8);
    if (clamped == grid_columns_) return;
    auto locked = ui_.lock();
    if (!locked) return;
    auto& ui = *locked;
    grid_columns_ = clamped;
    if (last_snapshot_) {
        // Drop the old row cells from the update index, then re-chunk.
        for (auto& [key, cells] : key_to_cells_) {
            std::erase_if(cells, [this](const ModelCellRef& c) { return row_models_.contains(c.model.get()); });
        }
        rebuild_direct_rows(*last_snapshot_);
        rebuild_sections();
        resolve_focus();
        refresh_on_screen();
    }
    // Acknowledge after the rows exist: Slint sizes cards from this value (G1).
    ui->set_picker_grid_columns(grid_columns_);
}

std::optional<std::string> PickerUiController::breadcrumb_path_at(int index) const {
    if (!last_snapshot_ || index < 0 ||
        static_cast<size_t>(index) >= last_snapshot_->breadcrumb_paths.size()) {
        return std::nullopt;
    }
    return std::string(last_snapshot_->arena.view(last_snapshot_->breadcrumb_paths[static_cast<size_t>(index)]));
}

std::optional<std::string> PickerUiController::title_for_path(std::string_view path) const {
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

void PickerUiController::clear_focus() {
    focus_ = {};
    publish_focus(false);
}

void PickerUiController::focus_move(int dir) {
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

void PickerUiController::focus_hero() {
    if (sections_.empty()) return;
    set_focus(0, 0, true);
}

void PickerUiController::focus_activate() {
    auto locked = ui_.lock();
    if (!locked) return;
    auto& ui = *locked;
    auto entry = focused_entry();
    if (!entry) return;
    const bool resume = entry->resumable;
    const std::string section = entry->entry_id.empty() ? focus_.section
                                                        : std::string(mpvx::app::kEntrySectionPrefix) + std::string(entry->entry_id);
    ui->invoke_picker_video_clicked(entry->path, resume, slint::SharedString(section));
}

std::optional<PickerUiController::VideoInfo> PickerUiController::video_info(std::string_view path) const {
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

std::string PickerUiController::viewed_playlist() const {
    if (!last_snapshot_ || last_snapshot_->nav_kind != mpvx::LibraryNavKind::Playlist) return {};
    return std::string(last_snapshot_->arena.view(last_snapshot_->current_folder_path));
}

std::optional<std::pair<std::string, std::string>> PickerUiController::first_playable_entry() const {
    if (viewed_playlist().empty()) return std::nullopt;
    const auto& snap = *last_snapshot_;
    for (const auto& item : snap.direct_videos) {
        if (item.unavailable) continue;
        return std::pair{std::string(snap.arena.view(item.path)),
                         std::string(mpvx::app::kEntrySectionPrefix) + std::string(snap.arena.view(item.entry_id))};
    }
    return std::nullopt;
}

mpvx::app::QueueRequest PickerUiController::queue_for_click(std::string_view section, std::string_view path) const {
    if (!last_snapshot_) return mpvx::app::lone_queue(std::string(path), title_for_path(path).value_or(""));
    return mpvx::app::build_picker_queue(*last_snapshot_, section, path);
}

void PickerUiController::set_ambient(VideoEntry& ve, uint32_t packed) {
    if (mpvx::ambient_state(packed) == mpvx::kAmbientValid) {
        ve.ambient = slint::Color::from_rgb_uint8(packed & 0xFF, (packed >> 8) & 0xFF, (packed >> 16) & 0xFF);
        ve.has_ambient = true;
    } else if (mpvx::ambient_state(packed) == mpvx::kAmbientNeutral) {
        ve.has_ambient = false;
    }
}

VideoEntry PickerUiController::to_video_entry(
    const mpvx::ScannedVideoItem& item,
    const mpvx::StringArena& arena) const
{
    VideoEntry ve{};  // {} matters: the generated struct leaves bools and numbers unset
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
    if (auto it = thumbnails_.find(item.cache_key); it != thumbnails_.end()) {
        ve.thumbnail = it->second.image;
        ve.has_thumbnail = true;
        if (it->second.has_bleed) {
            ve.bleed = it->second.bleed;
            ve.has_bleed = true;
        }
    } else {
        ve.has_thumbnail = false;
        ve.thumb_request = static_cast<int>(scan_gen_);
    }
    return ve;
}

void PickerUiController::rebuild_direct_rows(const mpvx::LibraryViewSnapshot& snap) {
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

const mpvx::ScannedVideoItem* PickerUiController::choose_hero(const mpvx::LibraryViewSnapshot& snap) {
    auto locked = ui_.lock();
    if (!locked) return nullptr;
    auto& ui = *locked;
    if (snap.nav_kind != mpvx::LibraryNavKind::Home || !ui->get_picker_search_query().empty()) {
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

void PickerUiController::rebuild_sections() {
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

void PickerUiController::locate_focus(int& si, int& idx) const {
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

void PickerUiController::resolve_focus() {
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

int PickerUiController::visual_column(const Section& s, int idx) const {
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

void PickerUiController::enter_section(int si, int col, bool from_above) {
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

void PickerUiController::set_focus(int si, int idx, bool scroll) {
    const Section& s = sections_[static_cast<size_t>(si)];
    focus_.section = s.key;
    focus_.id = s.ids[static_cast<size_t>(idx)];
    focus_.index = idx;
    publish_focus(scroll);
}

std::optional<VideoEntry> PickerUiController::focused_entry() const {
    int si = -1;
    int idx = -1;
    locate_focus(si, idx);
    if (si < 0) return std::nullopt;
    const auto& c = sections_[static_cast<size_t>(si)].cells[static_cast<size_t>(idx)];
    return c.model->row_data(c.row_index);
}

void PickerUiController::refresh_focused_entry() {
    auto locked = ui_.lock();
    if (!locked) return;
    auto& ui = *locked;
    if (auto e = focused_entry()) ui->set_picker_focused_entry(*e);
}

void PickerUiController::publish_focus(bool scroll) {
    auto locked = ui_.lock();
    if (!locked) return;
    auto& ui = *locked;
    ui->set_picker_focused_section(slint::SharedString(focus_.section));
    ui->set_picker_focused_id(slint::SharedString(focus_.id));
    if (auto e = focused_entry()) ui->set_picker_focused_entry(*e);
    if (scroll && focus_.section == "grid" && focus_.index >= 0) {
        ui->set_picker_grid_scroll_row(focus_.index / std::max(1, grid_columns_));
        ui->set_picker_grid_scroll_serial(++grid_scroll_serial_);
    }
}

void PickerUiController::refresh_now_playing() {
    auto locked = ui_.lock();
    if (!locked) return;
    auto& ui = *locked;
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
    now_playing_key_ = key;
    const auto it = key != 0 ? thumbnails_.find(key) : thumbnails_.end();
    const bool has = it != thumbnails_.end() && it->second.has_bleed;
    ui->set_picker_now_playing_has_bleed(has);
    if (has) ui->set_picker_now_playing_bleed(it->second.bleed);
}

} // namespace mpvx::app
