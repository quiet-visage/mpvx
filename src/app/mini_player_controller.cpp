#include "app/mini_player_controller.hpp"

#include "mpvx/renderer.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

namespace mpvx::app {

MiniPlayerController::MiniPlayerController(slint::ComponentWeakHandle<MainWindow> ui,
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

void MiniPlayerController::set_video_size(mpvx::VideoDisplaySize size) {
    aspect_ = size.aspect();
    if (auto ui = lock()) {
        (*ui)->set_video_aspect(size.valid() ? static_cast<float>(aspect_) : 16.0f / 9.0f);
    }
    if (mode_ != RenderTargetMode::FullToMini) {
        apply_target(); // never change the target while the shrink morph runs (§2.3 rule 4)
    }
}

void MiniPlayerController::on_window_resized() {
    // Not during the shrink morph either (§2.3 rule 4): settle_shrink() and expand()
    // recompute the target from the current geometry.
    if (mode_ == RenderTargetMode::Full) apply_target();
}

void MiniPlayerController::on_mini_geometry_changed() {
    if (mode_ == RenderTargetMode::Mini) apply_target();
}

void MiniPlayerController::enter_picker() {
    auto ui = lock();
    if (!ui) return;
    if (flush_progress_) flush_progress_(true);
    library_->request_refresh();
    (*ui)->set_active_popover(ActivePopover::None);

    // A file still opening (remote files take seconds) gets the tile too: it shows the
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

void MiniPlayerController::expand() {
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

void MiniPlayerController::leave_for_load() {
    auto ui = lock();
    if (ui && (*ui)->get_mini_active()) expand();
}

void MiniPlayerController::minimize() {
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

void MiniPlayerController::restore(bool resume) {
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

void MiniPlayerController::set_fps_cap(bool enabled) {
    fps_cap_ = enabled;
    update_frame_cap();
}

void MiniPlayerController::on_playback_state(mpvx::PlaybackState state) {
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

void MiniPlayerController::on_tracks(const std::vector<mpvx::MediaTrack>& tracks) {
    auto ui = lock();
    if (!ui || (*ui)->get_mini_state() == MiniState::Hidden || (*ui)->get_mini_closing()) return;
    if (tracks.empty() || std::ranges::any_of(tracks, [](const mpvx::MediaTrack& t) { return t.type == "video"; })) return;
    close_on_idle();
}

void MiniPlayerController::apply_target() {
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

void MiniPlayerController::settle_shrink(uint64_t gen) {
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

void MiniPlayerController::settle_restore(uint64_t gen) {
    // While the shrink is still settling, settle_shrink() turns the shadow on instead.
    if (gen != shadow_gen_ || mode_ != RenderTargetMode::Mini) return;
    if (auto ui = lock(); ui && (*ui)->get_mini_state() == MiniState::Tile) {
        (*ui)->set_mini_shadow(1.0f);
    }
}

void MiniPlayerController::close_on_idle() {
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

void MiniPlayerController::cancel_close() {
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

void MiniPlayerController::update_frame_cap() {
    auto ui = lock();
    const bool tile = ui && (*ui)->get_mini_state() == MiniState::Tile;
    renderer_->set_frame_cap(fps_cap_ && tile && mode_ == RenderTargetMode::Mini);
}

} // namespace mpvx::app
