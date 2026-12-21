#include "app/end_hud_controller.hpp"

#include "mpvx/thread_check.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

namespace mpvx::app {

EofAction decide_on_eof(const EofInputs& in) noexcept {
    if (in.pill) return EofAction::StayPaused;
    if (!in.has_next || !in.autoplay) return EofAction::ShowHud;
    return in.delay_s > 0 ? EofAction::Countdown : EofAction::AdvanceNow;
}

EndHudController::EndHudController(slint::ComponentWeakHandle<MainWindow> ui, Hooks hooks)
    : ui_(std::move(ui)), hooks_(std::move(hooks)) {}

void EndHudController::on_eof() {
    MPVX_ASSERT_GUI_THREAD();
    ended_ = true;
    dismissed_ = false;
    held_ = false;
    const EofInputs in{
        hooks_.autoplay && hooks_.autoplay(),
        hooks_.autoplay_delay_s ? std::clamp(hooks_.autoplay_delay_s(), 0, 10) : 0,
        hooks_.has_next && hooks_.has_next(),
        hooks_.in_pill && hooks_.in_pill(),
    };
    apply(decide_on_eof(in));
}

void EndHudController::apply(EofAction action) {
    switch (action) {
        case EofAction::AdvanceNow:
            play_next_now();
            return;
        case EofAction::Countdown:
            start_countdown();
            break;
        case EofAction::ShowHud:
        case EofAction::StayPaused:
            stop_countdown();
            break;
    }
    publish();
}

void EndHudController::on_autoplay_changed(bool on) {
    MPVX_ASSERT_GUI_THREAD();
    if (!ended_) return;
    if (!on) {
        // Off during a countdown cancels it; the HUD stays (§3.4).
        stop_countdown();
        publish();
        return;
    }
    // On while the HUD is up: play now, or count down from the full delay.
    if (!counting_) on_eof();
}

void EndHudController::on_queue_changed() {
    MPVX_ASSERT_GUI_THREAD();
    if (!ended_) return;
    if (!counting_ && !held_ && hooks_.has_next && hooks_.has_next() && hooks_.autoplay && hooks_.autoplay()) {
        on_eof();  // the list arrived after the end: Autoplay now has somewhere to go
        return;
    }
    if (counting_ && !(hooks_.has_next && hooks_.has_next())) stop_countdown();
    publish();
}

void EndHudController::reset() {
    MPVX_ASSERT_GUI_THREAD();
    ended_ = false;
    dismissed_ = false;
    held_ = false;
    stop_countdown();
    publish();
}

void EndHudController::dismiss() {
    MPVX_ASSERT_GUI_THREAD();
    dismissed_ = true;
    stop_countdown();
    publish();
}

void EndHudController::play_next_now() {
    MPVX_ASSERT_GUI_THREAD();
    const bool has_next = hooks_.has_next && hooks_.has_next();
    reset();
    if (has_next && hooks_.play_next) hooks_.play_next();
}

void EndHudController::cancel_countdown() {
    MPVX_ASSERT_GUI_THREAD();
    if (!counting_) return;
    held_ = true;
    stop_countdown();
    publish();
}

void EndHudController::start_countdown() {
    total_ms_ = std::clamp(hooks_.autoplay_delay_s ? hooks_.autoplay_delay_s() : 0, 1, 10) * 1000;
    elapsed_ms_ = 0;
    counting_ = true;
    timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(kTickMs), [this] { tick(); });
}

void EndHudController::stop_countdown() {
    counting_ = false;
    elapsed_ms_ = 0;
    timer_.stop();
}

void EndHudController::tick() {
    if (!counting_) return;
    elapsed_ms_ += kTickMs;
    if (elapsed_ms_ >= total_ms_) {
        play_next_now();
        return;
    }
    publish();
}

void EndHudController::publish() {
    auto ui = ui_.lock();
    if (!ui) return;
    MainWindow& w = **ui;
    const bool has_next = hooks_.has_next && hooks_.has_next();
    w.set_end_hud_active(ended_ && !dismissed_);
    w.set_end_hud_has_next(has_next);
    w.set_end_hud_next_title(slint::SharedString(has_next && hooks_.next_title ? hooks_.next_title() : std::string()));
    w.set_end_hud_counting(counting_);
    w.set_end_hud_countdown(counting_ && total_ms_ > 0 ? static_cast<float>(elapsed_ms_) / static_cast<float>(total_ms_)
                                                       : 0.0f);
    const int remaining_s = counting_ ? (total_ms_ - elapsed_ms_ + 999) / 1000 : 0;
    w.set_end_hud_seconds_left(remaining_s);
}

} // namespace mpvx::app
