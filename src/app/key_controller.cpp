#include "app/key_controller.hpp"

#include <algorithm>
#include <cmath>
#include <string_view>

// A new Action without a handler in execute() is a warning (§8.7).
#pragma GCC diagnostic warning "-Wswitch-enum"

namespace mpvx::app {

namespace {

// Slint's Key.Back (U+F748), which the Android backend sends for the Back button and gesture.
constexpr std::string_view kSystemBackKey = "\uF748";

constexpr double kSpeedStep = 0.25;
constexpr float kSpeedMin = 0.25f;
constexpr float kSpeedMax = 4.0f;

void set_speed(MainWindow& w, double speed) {
    const float s = std::clamp(static_cast<float>(std::round(speed * 20.0) / 20.0), kSpeedMin, kSpeedMax);
    w.set_playback_speed(s);
    w.invoke_speed_changed(s);
}

bool cycle_audio_track(MainWindow& w) {
    const auto tracks = w.get_audio_tracks();
    const std::size_t n = tracks ? tracks->row_count() : 0;
    if (n == 0) return false;
    std::size_t current = n - 1;
    for (std::size_t i = 0; i < n; ++i) {
        if (auto t = tracks->row_data(i); t && t->selected) current = i;
    }
    const std::size_t next_idx = (current + 1) % n;
    if (auto next = tracks->row_data(next_idx)) {
        // Optimistically update selection so rapid presses cycle instead of repeating the same track
        // before libmpv's async property-change event arrives.
        for (std::size_t i = 0; i < n; ++i) {
            if (auto t = tracks->row_data(i)) {
                const bool want = (i == next_idx);
                if (t->selected != want) {
                    t->selected = want;
                    tracks->set_row_data(i, *t);
                }
            }
        }
        w.invoke_audio_track_selected(next->id);
    }
    return true;
}

} // namespace

std::shared_ptr<KeyController> KeyController::install(const slint::ComponentHandle<MainWindow>& ui,
                                                      const Keymap& keymap, Hooks hooks) {
    std::shared_ptr<KeyController> self(new KeyController(slint::ComponentWeakHandle(ui), std::move(hooks)));
    self->set_keymap(keymap);
    ui->on_key_input([weak = std::weak_ptr(self)](const KeyInput& input, const KeyContext& ctx) {
        auto s = weak.lock();
        return s && s->handle(input, ctx);
    });
    return self;
}

bool KeyController::handle(const KeyInput& input, const KeyContext& ctx) {
    // The system Back button (Android, docs/android-port-spec.md §8.5) is not a bindable key:
    // it always runs Back, also from a text field. Unhandled (nothing to go back from), the
    // platform's default applies (Android: the activity closes).
    if (std::string_view(input.text) == kSystemBackKey) return !input.repeat ? execute(Action::Back, ctx) : true;
    const auto chord = normalize_key(std::string_view(input.text), input.ctrl, input.alt, input.shift, input.meta);
    if (!chord) return false;
    // Text-field rule (§8.4): while a text field has focus, only chords with Ctrl, Alt or
    // Super are dispatched; bare keys belong to the field.
    if (ctx.text_focused && !has(chord->mods, Mods::Ctrl | Mods::Alt | Mods::Super)) return false;
    const ContextMask active =
        active_contexts(ctx.view == AppViewMode::Player, ctx.mini != MiniState::Hidden, ctx.settings_open);
    const auto action = dispatcher_.resolve(*chord, active, false);
    if (!action) {
        // Inside Settings the Toggle sidebar binding collapses / expands the category rail, as
        // in the picker (spec §3.2). Picker actions are otherwise suppressed in Settings.
        if (ctx.settings_open && dispatcher_.resolve(*chord, ctx_bit(Ctx::Picker), false) == Action::ToggleSidebar) {
            if (auto ui = ui_.lock()) (*ui)->set_settings_rail_override(!(*ui)->get_settings_rail_override());
            return true;
        }
        const auto command = std::ranges::find_if(commands_, [&](const CommandKey& c) {
            return (active & ctx_bit(c.ctx)) != 0 && std::ranges::find(c.chords, *chord) != c.chords.end();
        });
        if (command == commands_.end() || !hooks_.run_command) return false;
        if (!input.repeat) hooks_.run_command(*command);
        return true;
    }
    // Auto-repeat of an action without Repeat::Allow is swallowed (holding F must not
    // flicker fullscreen).
    if (input.repeat && action_meta(*action).repeat != Repeat::Allow) return true;
    return execute(*action, ctx);
}

bool KeyController::execute(Action action, const KeyContext& ctx) {
    auto ui = ui_.lock();
    if (!ui) return false;
    MainWindow& w = **ui;
    switch (action) {
        case Action::PlayPause:
            w.invoke_play_pause_clicked();
            return true;
        case Action::Stop:
            w.invoke_stop_clicked();
            return true;
        case Action::Previous:
            w.invoke_prev_clicked();
            return true;
        case Action::Next:
            w.invoke_next_clicked();
            return true;
        case Action::SpeedUp:
            set_speed(w, static_cast<double>(w.get_playback_speed()) + kSpeedStep);
            return true;
        case Action::SpeedDown:
            set_speed(w, static_cast<double>(w.get_playback_speed()) - kSpeedStep);
            return true;
        case Action::ToggleAutoplay:
            if (!hooks_.toggle_autoplay) return false;
            hooks_.toggle_autoplay();
            return true;
        case Action::ResetSpeed:
            set_speed(w, hooks_.default_speed ? hooks_.default_speed() : 1.0);
            return true;
        case Action::SeekBackward:
            w.invoke_relative_seek_requested(-w.get_seek_step());
            return true;
        case Action::SeekForward:
            w.invoke_relative_seek_requested(w.get_seek_step());
            return true;
        case Action::VolumeUp: {
            const float v = std::min(w.get_volume_max(), w.get_volume() + w.get_volume_step());
            w.set_volume(v);
            w.invoke_volume_changed(v);
            return true;
        }
        case Action::VolumeDown: {
            const float v = std::max(0.0f, w.get_volume() - w.get_volume_step());
            w.set_volume(v);
            w.invoke_volume_changed(v);
            return true;
        }
        case Action::ToggleMute:
            w.invoke_mute_toggled();
            return true;
        case Action::CycleSubtitles:
            w.invoke_cycle_subtitles();
            return true;
        case Action::CycleAudioTrack:
            return cycle_audio_track(w);
        case Action::LoadExternalSubtitle:
            w.invoke_load_external_subtitle_clicked();
            return true;
        case Action::CycleAbLoop:
            w.invoke_ab_loop_cycled();
            return true;
        case Action::ClearAbLoop:
            w.invoke_ab_loop_cleared();
            return true;
        case Action::CycleLoopMode:
            w.invoke_loop_mode_cycled();
            return true;
        case Action::ToggleFullscreen:
            w.invoke_fullscreen_toggled();
            return true;
        case Action::ToggleMaximize:
            w.invoke_maximize_toggled();
            return true;
        case Action::Minimize:
            w.invoke_minimize_clicked();
            return true;
        case Action::Back:
            // One action, today's layered behaviour (§8.4).
            if (ctx.settings_open) return hooks_.back_in_settings && hooks_.back_in_settings();
            if (ctx.view == AppViewMode::Player) {
                if (w.get_active_popover() != ActivePopover::None) {
                    w.set_active_popover(ActivePopover::None);
                } else if (hooks_.dismiss_end_hud && hooks_.dismiss_end_hud()) {
                    // End-of-video HUD: dismissed, the player stays paused on the last frame
                    // (docs/playlists-queue-spec.md §4.3, R9).
                } else if (w.get_is_fullscreen()) {
                    w.invoke_fullscreen_toggled();
                } else {
                    w.invoke_return_to_picker_clicked();
                }
                return true;
            }
            if (!w.get_picker_search_query().empty()) {
                w.set_picker_search_query("");
                w.invoke_picker_search_changed("");
                w.invoke_focus_keys();
                return true;
            }
            if (w.get_has_video()) {
                w.invoke_return_to_player_clicked();
                return true;
            }
            return false;
        case Action::ToggleSidebar:
            w.invoke_toggle_sidebar();
            return true;
        case Action::FocusSearch:
            w.invoke_focus_search();
            return true;
        case Action::NavigateUp:
            w.invoke_picker_navigate_up();
            return true;
        case Action::RefreshLibrary:
            w.invoke_refresh_library_clicked();
            return true;
        case Action::OpenFile:
            w.invoke_open_file_clicked();
            return true;
        case Action::OpenFolder:
            w.invoke_picker_open_external_folder();
            return true;
        case Action::OpenUrl:
            w.set_active_popover(ActivePopover::OpenUrlModal);
            return true;
        case Action::FocusLeft:
            w.invoke_picker_focus_move(0);
            return true;
        case Action::FocusRight:
            w.invoke_picker_focus_move(1);
            return true;
        case Action::FocusUp:
            w.invoke_picker_focus_move(2);
            return true;
        case Action::FocusDown:
            w.invoke_picker_focus_move(3);
            return true;
        case Action::ActivateFocused:
            if (w.get_picker_focused_id().empty()) return false;
            w.invoke_picker_focus_activate();
            return true;
        case Action::FocusedMenu:
            if (w.get_picker_focused_id().empty()) return false;
            w.invoke_picker_open_focused_menu();
            return true;
        case Action::FocusUpNext:
            w.invoke_picker_focus_hero();
            return true;
        case Action::MiniPlayPause:
            if (ctx.mini == MiniState::Tile) {
                w.invoke_play_pause_clicked();
                return true;
            }
            if (ctx.mini == MiniState::Pill) {
                w.invoke_mini_restore_clicked(true);
                return true;
            }
            return false;
        case Action::PauseAndMinimize:
            if (ctx.mini != MiniState::Tile) return false;
            w.invoke_mini_minimize_clicked();
            return true;
        case Action::ShowQueue:
            if (!hooks_.toggle_queue || ctx.view != AppViewMode::Player) return false;
            hooks_.toggle_queue(false);
            return true;
        case Action::MiniShowQueue:
            if (!hooks_.toggle_queue || ctx.mini != MiniState::Tile) return false;
            hooks_.toggle_queue(true);
            return true;
        case Action::AddToPlaylist:
        case Action::QuickAddToPlaylist:
            if (!hooks_.add_to_playlist || ctx.view != AppViewMode::Player) return false;
            w.set_playlist_anchor_kind(0);  // the controls bar's list-plus
            hooks_.add_to_playlist(action == Action::QuickAddToPlaylist);
            return true;
        case Action::MiniAddToPlaylist:
        case Action::MiniQuickAddToPlaylist:
            if (!hooks_.add_to_playlist || ctx.mini != MiniState::Tile) return false;
            w.set_playlist_anchor_kind(1);  // the tile's list-plus
            hooks_.add_to_playlist(action == Action::MiniQuickAddToPlaylist);
            return true;
        case Action::OpenSettings:
            if (!hooks_.open_settings) return false;
            hooks_.open_settings();
            return true;
        case Action::MediaInfo:
            w.set_active_popover(ActivePopover::AppMenu);
            return true;
        case Action::Quit:
            w.invoke_close_clicked();
            return true;
    }
    return false;
}

} // namespace mpvx::app
