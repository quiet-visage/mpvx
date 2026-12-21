// End-of-video HUD and Autoplay (docs/playlists-queue-spec.md §3.4, §3.7, §4): the decision
// table, the controller's countdown and the HUD rendered by MainWindow.
#include "support/slint_testing.hpp"
#include "app-window.h"
#include "app/end_hud_controller.hpp"
#include "mpvx/thread_check.hpp"

#include <private/slint_testing_internal.h>
#ifndef SLINT_FEATURE_EXPERIMENTAL
#    define SLINT_FEATURE_EXPERIMENTAL  // prebuilt Slint gates ElementHandle behind this
#endif
#include <slint-testing.h>

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>

namespace {

void advance_ms(int ms) {
    for (int t = 0; t < ms; t += 100) slint::cbindgen_private::slint_mock_elapsed_time(100);
}

using mpvx::app::EofAction;
using mpvx::app::EofInputs;

// MainWindow + EndHudController with scripted hooks (the queue and config of main.cpp).
struct Harness {
    slint::ComponentHandle<MainWindow> ui = (ensure_slint_testing_backend(), MainWindow::create());
    bool autoplay = false;
    int delay = 0;
    bool has_next = true;
    bool pill = false;
    int played_next = 0;
    std::shared_ptr<mpvx::app::EndHudController> hud;

    Harness() {
        mpvx::mark_gui_thread();
        ui->window().set_size(slint::LogicalSize({1280.f, 720.f}));
        ui->set_view_mode(AppViewMode::Player);
        hud = std::make_shared<mpvx::app::EndHudController>(
            slint::ComponentWeakHandle(ui),
            mpvx::app::EndHudController::Hooks{
                .autoplay = [this] { return autoplay; },
                .autoplay_delay_s = [this] { return delay; },
                .has_next = [this] { return has_next; },
                .next_title = [] { return std::string("Episode 06"); },
                .in_pill = [this] { return pill; },
                .play_next = [this] { ++played_next; },
            });
    }
    bool shown(std::string_view label) const { return count(label) > 0; }
    std::size_t count(std::string_view label) const {
        return slint::testing::ElementHandle::find_by_accessible_label(ui, label).size();
    }
    void click(std::string_view label) {
        auto found = slint::testing::ElementHandle::find_by_accessible_label(ui, label);
        REQUIRE_FALSE(found.empty());
        found[0].invoke_accessible_default_action();
    }
};

} // namespace

TEST_CASE("EOF decision table", "[endhud]") {
    REQUIRE(mpvx::app::decide_on_eof(EofInputs{false, 0, true, false}) == EofAction::ShowHud);
    REQUIRE(mpvx::app::decide_on_eof(EofInputs{true, 0, true, false}) == EofAction::AdvanceNow);
    REQUIRE(mpvx::app::decide_on_eof(EofInputs{true, 3, true, false}) == EofAction::Countdown);
    // No next video: Autoplay has nothing to do, the end-of-queue form shows (§3.4).
    REQUIRE(mpvx::app::decide_on_eof(EofInputs{true, 0, false, false}) == EofAction::ShowHud);
    // The pill is paused by definition and never autoplays (§3.7).
    REQUIRE(mpvx::app::decide_on_eof(EofInputs{true, 0, true, true}) == EofAction::StayPaused);
}

TEST_CASE("Autoplay off: the HUD waits with Go to library, Play next and the switch", "[ui][endhud]") {
    Harness h;
    h.hud->on_eof();
    REQUIRE(h.ui->get_end_hud_visible());
    REQUIRE(h.ui->get_end_hud_has_next());
    REQUIRE(std::string(h.ui->get_end_hud_next_title()) == "Episode 06");
    REQUIRE(h.shown("Go to library"));
    REQUIRE(h.shown("Play next: Episode 06"));
    REQUIRE(h.count("Autoplay") == 2);  // the HUD's switch, beside the controls bar's
    advance_ms(5000);
    REQUIRE(h.played_next == 0);  // never surprise-play (§1.1 goal 2)

    int library = 0;
    h.ui->on_end_hud_library([&] { ++library; });
    h.click("Go to library");
    REQUIRE(library == 1);
}

TEST_CASE("Autoplay on with no delay plays the next video at once, without a HUD", "[ui][endhud]") {
    Harness h;
    h.autoplay = true;
    h.hud->on_eof();
    REQUIRE(h.played_next == 1);
    REQUIRE_FALSE(h.ui->get_end_hud_visible());
}

TEST_CASE("Autoplay countdown plays next when it runs out; switching off cancels it", "[ui][endhud]") {
    Harness h;
    h.autoplay = true;
    h.delay = 3;
    h.hud->on_eof();
    REQUIRE(h.ui->get_end_hud_visible());
    REQUIRE(h.ui->get_end_hud_counting());
    REQUIRE(h.ui->get_end_hud_seconds_left() == 3);
    advance_ms(1000);
    REQUIRE(h.ui->get_end_hud_seconds_left() == 2);
    REQUIRE(h.ui->get_end_hud_countdown() > 0.3f);
    REQUIRE(h.shown("Playing next in 2 s: Episode 06"));
    advance_ms(2100);
    REQUIRE(h.played_next == 1);
    REQUIRE_FALSE(h.ui->get_end_hud_visible());

    // Off during a countdown: cancelled, the HUD stays (§3.4).
    h.hud->on_eof();
    advance_ms(1000);
    h.autoplay = false;
    h.hud->on_autoplay_changed(false);
    REQUIRE_FALSE(h.ui->get_end_hud_counting());
    REQUIRE(h.ui->get_end_hud_visible());
    advance_ms(5000);
    REQUIRE(h.played_next == 1);

    // On while the HUD is up: the countdown starts from the full delay.
    h.autoplay = true;
    h.hud->on_autoplay_changed(true);
    REQUIRE(h.ui->get_end_hud_counting());
    REQUIRE(h.ui->get_end_hud_seconds_left() == 3);
    // Play next skips a running countdown.
    h.hud->play_next_now();
    REQUIRE(h.played_next == 2);
    advance_ms(5000);
    REQUIRE(h.played_next == 2);
}

TEST_CASE("Leaving the app cancels a countdown; the HUD stays and nothing plays", "[ui][endhud]") {
    Harness h;
    h.autoplay = true;
    h.delay = 3;
    h.hud->on_eof();
    advance_ms(1000);
    REQUIRE(h.ui->get_end_hud_counting());

    h.hud->cancel_countdown();
    REQUIRE_FALSE(h.ui->get_end_hud_counting());
    REQUIRE(h.ui->get_end_hud_visible());
    advance_ms(5000);
    REQUIRE(h.played_next == 0);
    // A queue update while hidden doesn't start it again.
    h.hud->on_queue_changed();
    REQUIRE_FALSE(h.ui->get_end_hud_counting());
    advance_ms(5000);
    REQUIRE(h.played_next == 0);

    // Back in the app the HUD still offers Play next, and the next end counts down again.
    h.hud->play_next_now();
    REQUIRE(h.played_next == 1);
    h.hud->on_eof();
    REQUIRE(h.ui->get_end_hud_counting());
}

TEST_CASE("Switching Autoplay on while the HUD waits plays next right away", "[ui][endhud]") {
    Harness h;
    h.hud->on_eof();
    h.autoplay = true;
    h.hud->on_autoplay_changed(true);
    REQUIRE(h.played_next == 1);
}

TEST_CASE("End of queue: Replay instead of Play next, and no Autoplay switch", "[ui][endhud]") {
    Harness h;
    h.has_next = false;
    h.autoplay = true;
    h.hud->on_eof();
    REQUIRE(h.ui->get_end_hud_visible());
    REQUIRE_FALSE(h.ui->get_end_hud_has_next());
    REQUIRE(h.shown("Replay"));
    REQUIRE(h.count("Autoplay") == 1);  // only the controls bar's: the HUD has none here
    REQUIRE(h.played_next == 0);
    int replay = 0;
    h.ui->on_end_hud_replay([&] { ++replay; });
    h.click("Replay");
    REQUIRE(replay == 1);

    // The queue resolves after the end (§3.1.1 step 4): the HUD switches to its normal form,
    // and Autoplay, being on, now has somewhere to go.
    h.has_next = true;
    h.hud->on_queue_changed();
    REQUIRE(h.played_next == 1);
}

TEST_CASE("Esc-style dismissal and leaving the end hide the HUD", "[ui][endhud]") {
    Harness h;
    h.hud->on_eof();
    h.hud->dismiss();
    REQUIRE_FALSE(h.ui->get_end_hud_visible());
    REQUIRE(h.hud->ended());  // still paused on the last frame
    h.hud->on_eof();
    REQUIRE(h.ui->get_end_hud_visible());
    h.hud->reset();  // seek, replay, a new file
    REQUIRE_FALSE(h.ui->get_end_hud_visible());
    REQUIRE_FALSE(h.hud->ended());
}

TEST_CASE("In the mini tile the end shows as a pulsing line; expanding reveals the HUD", "[ui][endhud][mini][regression][R2]") {
    Harness h;
    h.ui->set_view_mode(AppViewMode::Picker);
    h.ui->set_mini_state(MiniState::Tile);
    h.hud->on_eof();
    REQUIRE(h.ui->get_end_hud_active());
    REQUIRE_FALSE(h.ui->get_end_hud_visible());
    h.ui->set_mini_state(MiniState::Hidden);
    h.ui->set_view_mode(AppViewMode::Player);
    REQUIRE(h.ui->get_end_hud_visible());

    // R2: Autoplay plays the next video from the tile (main.cpp keeps the surface: §3.7).
    Harness t;
    t.ui->set_view_mode(AppViewMode::Picker);
    t.ui->set_mini_state(MiniState::Tile);
    t.autoplay = true;
    t.hud->on_eof();
    REQUIRE(t.played_next == 1);
    REQUIRE(t.ui->get_mini_state() == MiniState::Tile);

    // The pill never autoplays.
    Harness p;
    p.pill = true;
    p.autoplay = true;
    p.hud->on_eof();
    REQUIRE(p.played_next == 0);
}

TEST_CASE("R12: The Autoplay switch in the controls bar has visible text and toggles", "[ui][endhud][regression][R12]") {
    Harness h;
    h.ui->set_has_video(true);
    bool toggled_to = false;
    int toggles = 0;
    h.ui->on_autoplay_toggled([&](bool v) {
        toggled_to = v;
        ++toggles;
    });
    REQUIRE(h.shown("Autoplay"));
    h.click("Autoplay");
    REQUIRE(toggles == 1);
    REQUIRE(toggled_to);
    // The visible label is a real Text element, not just the switch's accessible label.
    REQUIRE_FALSE(slint::testing::ElementHandle::find_by_element_id(h.ui, "AutoplaySwitch::label").empty());
    auto chip = slint::testing::ElementHandle::find_by_accessible_label(h.ui, "Autoplay");
    REQUIRE(chip[0].accessible_role() == slint::language::AccessibleRole::Checkbox);
}

TEST_CASE("R7: Next is disabled at the end of the queue; Previous restarts at the first entry", "[ui][endhud][queue][regression][R7]") {
    Harness h;
    h.ui->set_has_video(true);
    h.ui->set_has_next(false);
    h.ui->set_has_prev(false);
    // R7: Previous stays enabled at the first entry, labelled Restart.
    auto restart = slint::testing::ElementHandle::find_by_accessible_label(h.ui, "Restart");
    REQUIRE_FALSE(restart.empty());
    REQUIRE(restart[0].accessible_enabled().value_or(false));
    auto next = slint::testing::ElementHandle::find_by_accessible_label(h.ui, "Next");
    REQUIRE_FALSE(next.empty());
    REQUIRE_FALSE(next[0].accessible_enabled().value_or(true));
    h.ui->set_has_next(true);
    h.ui->set_next_title("Episode 07");
    h.ui->set_has_prev(true);
    h.ui->set_prev_title("Episode 05");
    REQUIRE(h.shown("Next: Episode 07"));
    REQUIRE(h.shown("Previous: Episode 05"));
}
