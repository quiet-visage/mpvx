#include "app/playlist_controller.hpp"

#include "mpvx/thread_check.hpp"

#include <algorithm>
#include <format>
#include <unordered_set>
#include <utility>

namespace mpvx::app {

std::shared_ptr<PlaylistController> PlaylistController::install(const slint::ComponentHandle<MainWindow>& ui,
                                                                std::shared_ptr<PlaylistStore> store, Hooks hooks) {
    std::shared_ptr<PlaylistController> self(
        new PlaylistController(slint::ComponentWeakHandle(ui), std::move(store), std::move(hooks)));
    if (auto locked = self->ui_.lock()) self->wire(**locked);  // non-const access for the setters
    self->publish_sidebar();
    return self;
}

PlaylistController::PlaylistController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<PlaylistStore> store,
                                       Hooks hooks)
    : ui_(std::move(ui)), store_(std::move(store)), hooks_(std::move(hooks)) {}

void PlaylistController::wire(MainWindow& ui) {
    std::weak_ptr<PlaylistController> weak = shared_from_this();
    auto on = [weak](auto fn) {
        return [weak, fn](auto&&... args) {
            if (auto s = weak.lock()) fn(*s, std::forward<decltype(args)>(args)...);
        };
    };
    ui.on_playlist_popover_requested(on([](PlaylistController& s, slint::SharedString path) { s.open_popover(path); }));
    ui.on_save_queue_requested(on([](PlaylistController& s) { s.open_save_queue(); }));
    ui.on_playlist_filter_edited(on([](PlaylistController& s, slint::SharedString text) {
        s.model_.set_filter(std::string_view(text));
        s.publish_rows();
    }));
    ui.on_playlist_move(on([](PlaylistController& s, int delta) {
        s.model_.move(delta);
        s.publish_rows();
    }));
    ui.on_playlist_activate(on([](PlaylistController& s) {
        if (s.save_queue_mode_) {
            s.save_queue(s.model_.filter().empty() ? std::string_view(s.model_.suggested_name()) : std::string_view(s.model_.filter()));
            return;
        }
        s.handle(s.model_.activate());
    }));
    ui.on_playlist_row_clicked(on([](PlaylistController& s, int index) {
        if (index >= 0) s.handle(s.model_.activate_row(static_cast<std::size_t>(index)));
    }));
    ui.on_playlist_field_submitted(on([](PlaylistController& s) {
        if (s.save_queue_mode_) {
            s.save_queue(s.model_.filter().empty() ? std::string_view(s.model_.suggested_name()) : std::string_view(s.model_.filter()));
            return;
        }
        s.handle(s.model_.activate_field());
    }));
    ui.on_playlist_confirm_add_again(on([](PlaylistController& s) {
        const std::string id = std::exchange(s.confirm_id_, {});
        if (!id.empty()) s.add_to(id);
    }));
    ui.on_playlist_confirm_cancel(on([](PlaylistController& s) {
        s.confirm_id_.clear();
        if (s.confirm_from_quick_) {
            s.close_popover();
            return;
        }
        if (auto locked_ui = s.ui_.lock()) (*locked_ui)->set_playlist_confirm(false);  // back to the list (§5.4)
    }));
    ui.on_playlist_create_requested(on([](PlaylistController& s, slint::SharedString name) {
        auto id = s.store_->create(std::string_view(name));
        if (!id) {
            if (s.hooks_.notice) s.hooks_.notice("Couldn't create that playlist.");
            return;
        }
        if (s.hooks_.show_playlist) s.hooks_.show_playlist(*id);
    }));
    ui.on_playlist_entry_action(on([](PlaylistController& s, slint::SharedString id, slint::SharedString verb) {
        s.entry_action(std::string_view(id), std::string_view(verb));
    }));
    ui.on_playlist_play_clicked(on([](PlaylistController& s) {
        if (s.hooks_.play_view) s.hooks_.play_view();
    }));
    ui.on_playlist_rename_requested(on([](PlaylistController& s, slint::SharedString name) {
        const std::string id = s.hooks_.viewed_playlist ? s.hooks_.viewed_playlist() : std::string();
        if (id.empty()) return;
        if (!s.store_->rename(id, std::string_view(name)) && s.hooks_.notice) s.hooks_.notice("Couldn't rename the playlist.");
        if (s.hooks_.refresh_view) s.hooks_.refresh_view();  // the breadcrumb shows the name
    }));
    ui.on_playlist_delete_requested(on([](PlaylistController& s) {
        const std::string id = s.hooks_.viewed_playlist ? s.hooks_.viewed_playlist() : std::string();
        if (id.empty()) return;
        const std::string name = s.name_of(id);
        if (!s.store_->remove(id)) {
            if (s.hooks_.notice) s.hooks_.notice("Couldn't delete the playlist.");
            return;
        }
        if (s.hooks_.go_home) s.hooks_.go_home();
        if (s.hooks_.toast) {
            std::weak_ptr<PlaylistController> w = s.weak_from_this();
            s.hooks_.toast(std::format("Deleted {}", name), "Undo", [w, id] {
                if (auto self = w.lock(); self && self->store_->restore(id) && self->hooks_.show_playlist) {
                    self->hooks_.show_playlist(id);
                }
            });
        }
    }));
}

std::string PlaylistController::name_of(std::string_view playlist_id) const {
    auto p = store_->get(playlist_id);
    return p ? p->name : std::string();
}

PlaylistEntry PlaylistController::entry_for(const VideoRef& v) const {
    PlaylistEntry e;
    e.key = v.key;
    e.path = v.path;
    e.title = v.title;
    e.duration_sec = v.duration_sec;
    e.size = v.size;
    return e;
}

void PlaylistController::open_popover(std::string_view path) {
    MPVX_ASSERT_GUI_THREAD();
    auto video = hooks_.describe ? hooks_.describe(path) : std::nullopt;
    if (!video) return;
    subject_ = std::move(*video);
    save_queue_mode_ = false;
    confirm_id_.clear();
    confirm_from_quick_ = false;
    const auto ids = store_->containing(subject_->key);
    auto playlists = store_->list_by_changed();
    const std::string base = !subject_->folder_name.empty() ? subject_->folder_name : subject_->title;
    model_.reset(playlists, std::unordered_set<std::string>(ids.begin(), ids.end()), unique_playlist_name(base, playlists));
    auto ui = ui_.lock();
    if (!ui) return;
    (*ui)->set_playlist_popover_mode(PlaylistPopoverMode::Add);
    (*ui)->set_playlist_confirm(false);
    (*ui)->set_playlist_filter("");
    (*ui)->set_playlist_video_title(slint::SharedString(subject_->title));
    publish_rows();
    (*ui)->set_active_popover(ActivePopover::AddToPlaylist);
}

void PlaylistController::quick_add() {
    MPVX_ASSERT_GUI_THREAD();
    const auto target = store_->last_active();
    if (!target) {
        open_popover("");  // no playlists yet: name the first one (§5.5)
        return;
    }
    auto video = hooks_.describe ? hooks_.describe("") : std::nullopt;
    if (!video) return;
    const auto ids = store_->containing(video->key);
    if (std::ranges::find(ids, *target) != ids.end()) {
        // Duplicate confirmation still applies (§5.4), straight in the confirmation state.
        open_popover("");
        if (subject_) {
            confirm_from_quick_ = true;
            show_confirm(*target);
        }
        return;
    }
    subject_ = std::move(*video);
    add_to(*target);
}

void PlaylistController::open_save_queue() {
    MPVX_ASSERT_GUI_THREAD();
    const auto items = hooks_.queue_items ? hooks_.queue_items() : std::vector<QueueItem>{};
    if (items.empty()) return;
    const QueueSource src = hooks_.queue_source ? hooks_.queue_source() : QueueSource{};
    std::string base = src.name;
    if (src.kind == QueueSourceKind::Playlist && !base.empty()) base += " (copy)";
    if (base.empty()) base = items.front().title;
    auto playlists = store_->list_by_changed();
    subject_.reset();
    save_queue_mode_ = true;
    confirm_id_.clear();
    model_.reset({}, {}, unique_playlist_name(base, playlists));
    auto ui = ui_.lock();
    if (!ui) return;
    (*ui)->set_playlist_popover_mode(PlaylistPopoverMode::SaveQueue);
    (*ui)->set_playlist_confirm(false);
    (*ui)->set_playlist_filter("");
    publish_rows();
    (*ui)->set_active_popover(ActivePopover::AddToPlaylist);
}

void PlaylistController::publish_rows() {
    auto ui = ui_.lock();
    if (!ui) return;
    std::vector<PlaylistRow> rows;
    rows.reserve(model_.rows().size());
    for (const auto& r : model_.rows()) {
        rows.push_back(PlaylistRow{slint::SharedString(r.id), slint::SharedString(r.name),
                                   slint::SharedString(format_video_count(r.count)), r.contains,
                                   r.kind == PickerRow::Kind::Create});
    }
    (*ui)->set_playlist_rows(std::make_shared<slint::VectorModel<PlaylistRow>>(std::move(rows)));
    (*ui)->set_playlist_selected(model_.selected());
    (*ui)->set_playlist_placeholder(slint::SharedString(model_.suggested_name()));
    (*ui)->set_playlist_empty_state(model_.empty_state());
}

void PlaylistController::publish_sidebar() {
    auto ui = ui_.lock();
    if (!ui) return;
    std::vector<SidebarPlaylist> rows;
    for (const auto& p : store_->list_by_changed()) {
        rows.push_back(SidebarPlaylist{slint::SharedString(p.id), slint::SharedString(p.name),
                                       slint::SharedString(format_video_count(p.count))});
    }
    (*ui)->set_sidebar_playlists(std::make_shared<slint::VectorModel<SidebarPlaylist>>(std::move(rows)));
}

void PlaylistController::on_store_changed() {
    MPVX_ASSERT_GUI_THREAD();
    publish_sidebar();
    const std::string viewed = hooks_.viewed_playlist ? hooks_.viewed_playlist() : std::string();
    if (!viewed.empty() && hooks_.refresh_view) hooks_.refresh_view();  // §7.6
}

void PlaylistController::handle(const PickerActivation& a) {
    switch (a.kind) {
        case PickerActivation::Kind::None:
            return;
        case PickerActivation::Kind::Add:
            add_to(a.id);
            return;
        case PickerActivation::Kind::AddDuplicate:
            show_confirm(a.id);
            return;
        case PickerActivation::Kind::Create: {
            auto id = store_->create(a.name);
            if (!id) {
                if (hooks_.notice) hooks_.notice("Couldn't create that playlist.");
                return;
            }
            add_to(*id);
            return;
        }
    }
}

void PlaylistController::show_confirm(const std::string& playlist_id) {
    confirm_id_ = playlist_id;
    auto ui = ui_.lock();
    if (!ui) return;
    (*ui)->set_playlist_confirm_name(slint::SharedString(name_of(playlist_id)));
    (*ui)->set_playlist_confirm(true);
}

void PlaylistController::add_to(const std::string& playlist_id) {
    if (!subject_) return;
    const std::string name = name_of(playlist_id);
    auto entry_id = store_->add(playlist_id, entry_for(*subject_));
    close_popover();
    if (!entry_id) {
        if (hooks_.notice) hooks_.notice(std::format("Couldn't add to {}.", name));
        return;
    }
    if (hooks_.toast) {
        std::weak_ptr<PlaylistController> w = weak_from_this();
        // Undo removes exactly that entry (by entry id), never another copy (§5.3).
        hooks_.toast(std::format("Added to {}", name), "Undo", [w, playlist_id, eid = *entry_id] {
            if (auto self = w.lock()) (void)self->store_->remove_entry(playlist_id, eid);
        });
    }
}

void PlaylistController::save_queue(std::string_view name) {
    const auto items = hooks_.queue_items ? hooks_.queue_items() : std::vector<QueueItem>{};
    auto id = store_->create(name);
    if (!id) {
        if (hooks_.notice) hooks_.notice("Couldn't create that playlist.");
        return;
    }
    std::vector<PlaylistEntry> entries;
    entries.reserve(items.size());
    for (const auto& it : items) {
        PlaylistEntry e;
        e.path = it.path;
        e.key = hooks_.key_for ? hooks_.key_for(it.path) : it.path;
        e.title = it.title;
        entries.push_back(std::move(e));
    }
    // A new playlist: duplicate confirmation doesn't apply (§5.8).
    const std::size_t added = store_->add_all(*id, std::move(entries));
    close_popover();
    if (hooks_.toast) {
        std::weak_ptr<PlaylistController> w = weak_from_this();
        hooks_.toast(std::format("Saved {} to {}", format_video_count(added), name_of(*id)), "Show", [w, id = *id] {
            if (auto self = w.lock(); self && self->hooks_.show_playlist) self->hooks_.show_playlist(id);
        });
    }
}

void PlaylistController::entry_action(std::string_view entry_id, std::string_view verb) {
    const std::string pid = hooks_.viewed_playlist ? hooks_.viewed_playlist() : std::string();
    if (pid.empty()) return;
    auto pl = store_->get(pid);
    if (!pl) return;
    const auto it = std::ranges::find(pl->entries, entry_id, &PlaylistEntry::id);
    if (it == pl->entries.end()) return;
    const auto index = static_cast<std::size_t>(std::distance(pl->entries.begin(), it));
    if (verb == "remove") {
        PlaylistEntry removed = *it;
        if (!store_->remove_entry(pid, entry_id)) return;
        if (hooks_.toast) {
            std::weak_ptr<PlaylistController> w = weak_from_this();
            hooks_.toast(std::format("Removed from {}", pl->name), "Undo", [w, pid, removed, index] {
                if (auto self = w.lock()) (void)self->store_->restore_entry(pid, removed, index);
            });
        }
    } else if (verb == "up") {
        if (index > 0) (void)store_->move_entry(pid, entry_id, index - 1);
    } else if (verb == "down") {
        (void)store_->move_entry(pid, entry_id, index + 1);
    } else if (verb == "top") {
        (void)store_->move_entry(pid, entry_id, 0);
    }
}

void PlaylistController::close_popover() {
    confirm_id_.clear();
    confirm_from_quick_ = false;
    if (auto ui = ui_.lock(); ui && (*ui)->get_active_popover() == ActivePopover::AddToPlaylist) {
        (*ui)->set_active_popover(ActivePopover::None);
    }
}

} // namespace mpvx::app
