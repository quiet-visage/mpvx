// Up Next: seeing and editing the watch queue (docs/playlists-queue-spec.md §3.9).
#include "app-window.h"
#include "app/queue_controller.hpp"
#include "mpvx/queue.hpp"
#include "mpvx/thread_check.hpp"

#include <private/slint_testing_internal.h>
#ifndef SLINT_FEATURE_EXPERIMENTAL
#    define SLINT_FEATURE_EXPERIMENTAL  // prebuilt Slint gates ElementHandle behind this
#endif
#include <slint-testing.h>

#include <catch2/catch_test_macros.hpp>

#include <format>
#include <memory>
#include <string>
#include <vector>

namespace {

void ensure_slint_testing_backend() {
    static const bool initialized = []() {
        slint::cbindgen_private::slint_testing_init_backend();
        return true;
    }();
    (void)initialized;
}

std::vector<mpvx::QueueItem> episodes(int n) {
    std::vector<mpvx::QueueItem> out;
    for (int i = 1; i <= n; ++i) out.push_back({std::format("/v/ep{}.mkv", i), std::format("Episode {}", i)});
    return out;
}

struct Harness {
    slint::ComponentHandle<MainWindow> ui = (ensure_slint_testing_backend(), MainWindow::create());
    std::shared_ptr<mpvx::PlaybackQueue> queue = std::make_shared<mpvx::PlaybackQueue>();
    std::shared_ptr<mpvx::app::QueueController> ctrl;
    std::vector<std::string> played;                         // play_entry
    std::vector<std::pair<std::string, std::string>> started;  // play_new (path, section)
    std::vector<std::string> notices;
    int edits = 0;
    bool loop = false;

    Harness() {
        mpvx::mark_gui_thread();
        ui->window().set_size(slint::LogicalSize({1280.f, 900.f}));
        ui->set_view_mode(AppViewMode::Player);
        ctrl = mpvx::app::QueueController::install(
            ui, queue,
            mpvx::app::QueueController::Hooks{
                .play_entry = [this](const std::string& p) { played.push_back(p); },
                .play_new = [this](const std::string& p, const std::string& s) { started.emplace_back(p, s); },
                .title_for = [](std::string_view p) { return "Title of " + std::string(p); },
                .notice = [this](std::string t) { notices.push_back(std::move(t)); },
                .queue_edited = [this] { ++edits; },
                .loop_on = [this] { return loop; },
            });
    }
    std::string row_title(std::size_t i) const { return std::string(ui->get_queue_rows()->row_data(i)->title); }
    bool shown(std::string_view label) const {
        return !slint::testing::ElementHandle::find_by_accessible_label(ui, label).empty();
    }
    void click(std::string_view label) {
        auto found = slint::testing::ElementHandle::find_by_accessible_label(ui, label);
        REQUIRE_FALSE(found.empty());
        found[0].invoke_accessible_default_action();
    }
    void press(std::u8string_view k) {
        const auto* p = reinterpret_cast<const char*>(k.data());
        ui->window().dispatch_key_press_event(slint::SharedString(std::string_view(p, k.size())));
        ui->window().dispatch_key_release_event(slint::SharedString(std::string_view(p, k.size())));
    }
};

} // namespace

TEST_CASE("Up Next lists the queue with the current entry and the earlier ones marked", "[ui][queue][upnext]") {
    Harness h;
    h.queue->replace({mpvx::QueueSourceKind::Folder, "/v", "Anime"}, episodes(5), 2);
    h.ctrl->toggle();
    REQUIRE(h.ui->get_active_popover() == ActivePopover::Queue);
    auto rows = h.ui->get_queue_rows();
    REQUIRE(rows->row_count() == 5);
    REQUIRE(rows->row_data(0)->past);
    REQUIRE_FALSE(rows->row_data(2)->past);
    REQUIRE(rows->row_data(2)->current);
    REQUIRE(h.ui->get_queue_highlight() == 2);  // starts at the current entry
    REQUIRE(std::string(h.ui->get_queue_header()) == "Anime · 5 videos");
    REQUIRE(h.shown("Episode 3, playing"));
    REQUIRE(h.shown("Remove Episode 4 from the queue"));
    REQUIRE_FALSE(h.shown("Remove Episode 3 from the queue"));  // the current entry can't be removed

    h.ctrl->toggle();  // Q again closes it
    REQUIRE(h.ui->get_active_popover() == ActivePopover::None);
}

TEST_CASE("Clicking an entry jumps to it on the current surface; the popover stays", "[ui][queue][upnext]") {
    Harness h;
    h.queue->replace({mpvx::QueueSourceKind::Folder, "/v", "Anime"}, episodes(5), 0);
    h.ctrl->toggle();
    h.click("Episode 4");
    REQUIRE(h.played == std::vector<std::string>{"/v/ep4.mkv"});
    REQUIRE(h.queue->position() == 3);
    REQUIRE(h.ui->get_active_popover() == ActivePopover::Queue);
    REQUIRE(h.ui->get_queue_rows()->row_data(3)->current);
    h.click("Episode 4, playing");  // the current entry: nothing
    REQUIRE(h.played.size() == 1);
}

TEST_CASE("Removing entries never removes the current one", "[ui][queue][upnext]") {
    Harness h;
    h.queue->replace({mpvx::QueueSourceKind::Folder, "/v", "Anime"}, episodes(4), 1);
    h.ctrl->toggle();
    h.click("Remove Episode 1 from the queue");
    REQUIRE(h.queue->size() == 3);
    REQUIRE(h.queue->current()->path == "/v/ep2.mkv");
    REQUIRE(h.edits == 1);  // Next / HUD refreshed
    REQUIRE(h.ui->get_queue_rows()->row_count() == 3);
    h.ctrl->remove(static_cast<int>(h.queue->position()));
    REQUIRE(h.queue->size() == 3);
    REQUIRE(h.edits == 1);
}

TEST_CASE("Up Next keys: arrows move the highlight, Enter jumps, Delete removes, Esc closes", "[ui][queue][upnext]") {
    Harness h;
    h.queue->replace({mpvx::QueueSourceKind::Folder, "/v", "Anime"}, episodes(5), 1);
    h.ctrl->toggle();
    using namespace slint::platform::key_codes;
    h.press(DownArrow);
    h.press(DownArrow);
    REQUIRE(h.ui->get_queue_highlight() == 3);
    h.press(Delete);
    REQUIRE(h.queue->size() == 4);
    REQUIRE(h.row_title(3) == "Episode 5");
    h.press(UpArrow);
    h.press(UpArrow);
    h.press(UpArrow);
    h.press(UpArrow);
    REQUIRE(h.ui->get_queue_highlight() == 0);  // clamped
    h.press(u8"\n");
    REQUIRE(h.played == std::vector<std::string>{"/v/ep1.mkv"});
    h.press(Escape);
    REQUIRE(h.ui->get_active_popover() == ActivePopover::None);
}

TEST_CASE("Play next and Add to queue edit the queue; with nothing loaded they play", "[ui][queue][upnext]") {
    Harness h;
    h.ctrl->queue_action("/lib/a.mkv", "next", "grid");
    REQUIRE(h.started == std::vector<std::pair<std::string, std::string>>{{"/lib/a.mkv", "grid"}});
    REQUIRE(h.queue->empty());  // main.cpp's start_playback builds the queue

    h.queue->replace({mpvx::QueueSourceKind::Folder, "/v", "Anime"}, episodes(3), 0);
    h.ctrl->queue_action("/lib/x.mkv", "next", "grid");
    h.ctrl->queue_action("/lib/y.mkv", "append", "grid");
    REQUIRE(h.queue->size() == 5);
    REQUIRE(h.queue->peek_next(false)->path == "/lib/x.mkv");
    REQUIRE(h.queue->peek_next(false)->title == "Title of /lib/x.mkv");
    REQUIRE(h.queue->items().back().path == "/lib/y.mkv");
    REQUIRE(h.notices == std::vector<std::string>{"Playing next: Title of /lib/x.mkv", "Added to queue"});
    REQUIRE(h.edits == 2);
    REQUIRE(h.played.empty());  // never starts playback while something is loaded
}

TEST_CASE("Up Next shows a loading row for a queue still being listed, and Loop queue", "[ui][queue][upnext]") {
    Harness h;
    h.queue->replace({mpvx::QueueSourceKind::Folder, {}, {}}, episodes(1), 0, /*provisional=*/true);
    h.loop = true;
    h.ctrl->toggle();
    REQUIRE(h.ui->get_queue_loading());
    REQUIRE(h.ui->get_queue_loop());
    REQUIRE(std::string(h.ui->get_queue_header()) == "1 video");
    // Resolution arrives: the rows follow.
    REQUIRE(h.queue->resolve(h.queue->generation(), episodes(4)));
    h.ctrl->refresh();
    REQUIRE_FALSE(h.ui->get_queue_loading());
    REQUIRE(h.ui->get_queue_rows()->row_count() == 4);
}

TEST_CASE("The controls bar opens Up Next; its footer asks for the save form", "[ui][queue][upnext]") {
    Harness h;
    h.ui->set_has_video(true);
    h.queue->replace({mpvx::QueueSourceKind::Folder, "/v", "Anime"}, episodes(2), 0);
    h.click("Up Next");  // the controls bar button
    REQUIRE(h.ui->get_active_popover() == ActivePopover::Queue);
    REQUIRE(h.ui->get_queue_anchor_kind() == 0);
    int save = 0;
    h.ui->on_save_queue_requested([&] { ++save; });
    h.click("Save queue as playlist…");
    REQUIRE(save == 1);
}
