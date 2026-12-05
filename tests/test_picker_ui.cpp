#include "app-window.h"
#include "mpvx/core.hpp"

#include <private/slint_testing_internal.h>
#ifndef SLINT_FEATURE_EXPERIMENTAL
#    define SLINT_FEATURE_EXPERIMENTAL  // prebuilt Slint gates ElementHandle behind this
#endif
#include <slint-testing.h>

#include <catch2/catch_test_macros.hpp>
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

VideoEntry make_test_entry(std::string id, std::string path, std::string title, float progress, bool resumable = false) {
    VideoEntry e;
    e.id = slint::SharedString(id);
    e.path = slint::SharedString(path);
    e.title = slint::SharedString(title);
    e.subtitle = slint::SharedString("MKV · 1.2 GB");
    e.duration_text = slint::SharedString("10:00");
    e.duration_sec = 600.0f;
    e.position_sec = 600.0f * progress;
    e.progress = progress;
    e.watched = (progress >= 0.95f);
    e.resumable = resumable || (!e.watched && progress >= 0.05f && progress < 0.95f);
    e.has_thumbnail = false;
    return e;
}

} // namespace

TEST_CASE("Picker UI boot mode and view transitions", "[ui][picker]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();

    REQUIRE(ui->get_view_mode() == AppViewMode::Picker);
    REQUIRE(ui->get_sidebar_open() == true);
    REQUIRE(ui->get_active_nav_kind() == PickerNavKind::Home);

    ui->set_view_mode(AppViewMode::Player);
    REQUIRE(ui->get_view_mode() == AppViewMode::Player);

    bool return_to_picker_fired = false;
    ui->on_return_to_picker_clicked([&]() {
        return_to_picker_fired = true;
        ui->set_view_mode(AppViewMode::Picker);
    });
    ui->invoke_return_to_picker_clicked();
    REQUIRE(return_to_picker_fired);
    REQUIRE(ui->get_view_mode() == AppViewMode::Picker);
}

TEST_CASE("Picker UI sidebar collapse via Ctrl+B", "[ui][picker]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    REQUIRE(ui->get_sidebar_open() == true);

    ui->set_sidebar_open(!ui->get_sidebar_open());
    REQUIRE(ui->get_sidebar_open() == false);

    ui->set_sidebar_open(!ui->get_sidebar_open());
    REQUIRE(ui->get_sidebar_open() == true);
}

TEST_CASE("Picker UI card click and resume callback", "[ui][picker]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();

    std::string clicked_path;
    bool clicked_resume = false;
    std::string clicked_section;
    ui->on_picker_video_clicked([&](slint::SharedString path, bool resume, slint::SharedString section) {
        clicked_path = std::string(path);
        clicked_resume = resume;
        clicked_section = std::string(section);
    });

    auto row_model = std::make_shared<slint::VectorModel<VideoEntry>>(std::vector<VideoEntry>{
        make_test_entry("0001", "/videos/sample.mkv", "Sample Video", 0.45f)
    });
    auto rows = std::make_shared<slint::VectorModel<VideoGridRow>>(std::vector<VideoGridRow>{
        VideoGridRow{0, row_model}
    });
    ui->set_picker_direct_video_rows(rows);

    ui->invoke_picker_video_clicked(slint::SharedString("/videos/sample.mkv"), true, slint::SharedString("grid"));
    REQUIRE(clicked_path == "/videos/sample.mkv");
    REQUIRE(clicked_resume == true);
    REQUIRE(clicked_section == "grid");
}

TEST_CASE("R5: A card click reports its focus section, which picks the queue", "[ui][picker][queue][regression][R5]") {
    // docs/playlists-queue-spec.md §7.4: the section id is the keyboard-focus id; a shelf's is its
    // folder path, stable while shelves stream in (an index is not).
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    ui->window().set_size(slint::LogicalSize({1280.f, 2800.f}));
    std::vector<std::pair<std::string, std::string>> clicks;  // (path, section)
    ui->on_picker_video_clicked([&](slint::SharedString path, bool, slint::SharedString section) {
        clicks.emplace_back(std::string(path), std::string(section));
    });

    auto grid_row = std::make_shared<slint::VectorModel<VideoEntry>>(std::vector<VideoEntry>{
        make_test_entry("0001", "/videos/root.mkv", "Root Video", 0.0f)});
    ui->set_picker_direct_video_rows(std::make_shared<slint::VectorModel<VideoGridRow>>(
        std::vector<VideoGridRow>{VideoGridRow{0, grid_row}}));
    auto shelf_items = std::make_shared<slint::VectorModel<VideoEntry>>(std::vector<VideoEntry>{
        make_test_entry("0002", "/videos/Anime/ep1.mkv", "Shelf Video", 0.0f)});
    ui->set_picker_shelves(std::make_shared<slint::VectorModel<ShelfSection>>(std::vector<ShelfSection>{
        ShelfSection{slint::SharedString("/videos/Anime"), slint::SharedString("Anime"), 1, shelf_items}}));

    auto click = [&](std::string_view label) {
        auto found = slint::testing::ElementHandle::find_by_accessible_label(ui, label);
        REQUIRE_FALSE(found.empty());
        found[0].invoke_accessible_default_action();
    };
    click("Root Video");
    click("Shelf Video");
    REQUIRE(clicks.size() == 2);
    REQUIRE(clicks[0] == std::pair<std::string, std::string>{"/videos/root.mkv", "grid"});
    REQUIRE(clicks[1] == std::pair<std::string, std::string>{"/videos/Anime/ep1.mkv", "/videos/Anime"});
}

TEST_CASE("Picker UI fine-grained nested set_row_data thumbnail update", "[ui][picker]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();

    auto shelf_items = std::make_shared<slint::VectorModel<VideoEntry>>(std::vector<VideoEntry>{
        make_test_entry("aaaa", "/videos/Movies/A.mkv", "Movie A", 0.0f),
        make_test_entry("bbbb", "/videos/Movies/B.mkv", "Movie B", 0.5f),
    });
    auto shelves = std::make_shared<slint::VectorModel<ShelfSection>>(std::vector<ShelfSection>{
        ShelfSection{slint::SharedString("/videos/Movies"), slint::SharedString("Movies"), 2, shelf_items}
    });
    ui->set_picker_shelves(shelves);

    // Mutate only cell 1 inside the inner VectorModel without resetting parent shelf
    slint::SharedPixelBuffer<slint::Rgba8Pixel> pix(4, 4);
    auto entry_opt = shelf_items->row_data(1);
    REQUIRE(entry_opt.has_value());
    VideoEntry updated = *entry_opt;
    updated.thumbnail = slint::Image(pix);
    updated.has_thumbnail = true;
    shelf_items->set_row_data(1, updated);

    auto after = shelf_items->row_data(1);
    REQUIRE(after.has_value());
    REQUIRE(after->has_thumbnail == true);
    REQUIRE(shelf_items->row_data(0)->has_thumbnail == false);
    REQUIRE(ui->get_picker_shelves()->row_count() == 1);
}

TEST_CASE("Picker UI See all drill-down and search callbacks", "[ui][picker]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();

    PickerNavKind last_kind = PickerNavKind::Home;
    std::string last_path;
    ui->on_picker_nav_selected([&](PickerNavKind k, slint::SharedString p) {
        last_kind = k;
        last_path = std::string(p);
    });

    ui->invoke_picker_nav_selected(PickerNavKind::Folder, slint::SharedString("/videos/Anime"));
    REQUIRE(last_kind == PickerNavKind::Folder);
    REQUIRE(last_path == "/videos/Anime");

    std::string search_q;
    ui->on_picker_search_changed([&](slint::SharedString q) {
        search_q = std::string(q);
    });
    ui->invoke_picker_search_changed(slint::SharedString("Dune"));
    REQUIRE(search_q == "Dune");
}

TEST_CASE("HeroStage and VideoCard gate strictly on precomputed entry.resumable and entry.watched",
          "[ui][picker][watch_history][B6][B9]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    ui->set_view_mode(AppViewMode::Picker);
    ui->set_active_nav_kind(PickerNavKind::Home);
    ui->window().set_size(slint::LogicalSize({1280.0f, 720.0f}));
    ui->show();

    auto find = [&](std::string_view label) {
        return slint::testing::ElementHandle::find_by_accessible_label(ui, label);
    };

    // 1. progress == 0.02, resumable == false -> only "Play", no "Play from start" (B6)
    auto hero_model = std::make_shared<slint::VectorModel<VideoEntry>>();
    VideoEntry brief = make_test_entry("h1", "/videos/brief.mkv", "Brief Clip", 0.02f);
    brief.resumable = false;
    hero_model->push_back(brief);
    ui->set_picker_hero(hero_model);
    CHECK(find("Play").size() >= 1);
    CHECK(find("Play from start").empty());

    // 2. watched == true, resumable == false -> only "Play", no "Play from start"
    VideoEntry done = make_test_entry("h2", "/videos/done.mkv", "Done Movie", 1.0f);
    done.watched = true;
    done.resumable = false;
    hero_model->set_row_data(0, done);
    CHECK(find("Play").size() >= 1);
    CHECK(find("Play from start").empty());

    // 3. resumable == true -> both "Resume · ..." and "Play from start"
    VideoEntry in_prog = make_test_entry("h3", "/videos/inprog.mkv", "In Progress", 0.4f);
    in_prog.subtitle = slint::SharedString("6:00 left");
    in_prog.resumable = true;
    in_prog.watched = false;
    hero_model->set_row_data(0, in_prog);
    CHECK(find("Resume · 6:00 left").size() >= 1);
    CHECK(find("Play from start").size() >= 1);

    // 4. VideoCard watched checkmark gated strictly on watched (not progress >= 0.95) (B9)
    VideoEntry high_unwatched = make_test_entry("c1", "/videos/high.mkv", "High Unwatched", 0.96f);
    high_unwatched.watched = false;
    high_unwatched.resumable = false;
    auto row_model = std::make_shared<slint::VectorModel<VideoEntry>>(std::vector<VideoEntry>{high_unwatched});
    ui->set_picker_direct_video_rows(std::make_shared<slint::VectorModel<VideoGridRow>>(
        std::vector<VideoGridRow>{VideoGridRow{0, row_model}}));
    CHECK(find("Watched").empty());

    high_unwatched.watched = true;
    row_model->set_row_data(0, high_unwatched);
    CHECK(find("Watched").size() >= 1);

    ui->hide();
}

TEST_CASE("Sidebar exposes History and Recently Added; fixed-order views hide Sort pill",
          "[ui][picker][watch_history][G1][B12]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    ui->set_view_mode(AppViewMode::Picker);
    ui->set_sidebar_open(true);
    ui->window().set_size(slint::LogicalSize({1280.0f, 720.0f}));
    ui->show();

    auto find = [&](std::string_view label) {
        return slint::testing::ElementHandle::find_by_accessible_label(ui, label);
    };
    auto find_buttons = [&](std::string_view label) {
        std::vector<slint::testing::ElementHandle> out;
        for (const auto& e : find(label)) {
            if (e.accessible_role() == slint::language::AccessibleRole::Button) out.push_back(e);
        }
        return out;
    };

    PickerNavKind navigated = PickerNavKind::Home;
    ui->on_picker_nav_selected([&](PickerNavKind k, slint::SharedString) {
        navigated = k;
        ui->set_active_nav_kind(k);
    });

    auto hist_btn = find_buttons("Watch history");
    REQUIRE(hist_btn.size() == 1);
    auto recent_btn = find_buttons("Recently Added");
    REQUIRE(recent_btn.size() == 1);

    // Clicking History navigates to PickerNavKind::History and hides Sort pill
    hist_btn[0].invoke_accessible_default_action();
    REQUIRE(navigated == PickerNavKind::History);
    CHECK(find_buttons("Sort: Name").empty());

    // ContinueWatching and Recent also hide Sort pill; Home shows it
    ui->set_active_nav_kind(PickerNavKind::ContinueWatching);
    CHECK(find_buttons("Sort: Name").empty());
    ui->set_active_nav_kind(PickerNavKind::Recent);
    CHECK(find_buttons("Sort: Name").empty());
    ui->set_active_nav_kind(PickerNavKind::Home);
    CHECK(find_buttons("Sort: Name").size() == 1);

    ui->hide();
}

TEST_CASE("Card context menu exposes in-progress reset and History removal including unavailable cards",
          "[ui][picker][watch_history][G3][G5]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    ui->set_view_mode(AppViewMode::Picker);
    ui->set_sidebar_open(false);
    ui->set_picker_scanning(false);
    ui->window().set_size(slint::LogicalSize({1280.0f, 720.0f}));
    ui->show();

    auto find_buttons = [&](std::string_view label) {
        std::vector<slint::testing::ElementHandle> out;
        for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(ui, label)) {
            if (e.accessible_role() == slint::language::AccessibleRole::Button) out.push_back(e);
        }
        return out;
    };

    std::string marked_path;
    bool marked_val = true;
    int mark_calls = 0;
    ui->on_picker_mark_watched([&](slint::SharedString path, bool watched) {
        marked_path = std::string(path);
        marked_val = watched;
        ++mark_calls;
    });

    auto open_card_menu = [&](std::string_view card_title) {
        auto cards = find_buttons(card_title);
        REQUIRE(cards.size() == 1);
        const auto pos = cards[0].absolute_position();
        const auto sz = cards[0].size();
        const slint::LogicalPosition pt({pos.x + sz.width * 0.5f, pos.y + sz.height * 0.4f});
        ui->window().dispatch_pointer_press_event(pt, slint::PointerEventButton::Right);
        ui->window().dispatch_pointer_release_event(pt, slint::PointerEventButton::Right);
    };

    // 1. In-progress card in Folder view -> both "Mark as watched" and "Reset watch progress"
    ui->set_active_nav_kind(PickerNavKind::Folder);
    VideoEntry in_prog = make_test_entry("m1", "/videos/ep1.mkv", "Episode One", 0.45f, true);
    auto row1 = std::make_shared<slint::VectorModel<VideoEntry>>(std::vector<VideoEntry>{in_prog});
    ui->set_picker_direct_video_rows(std::make_shared<slint::VectorModel<VideoGridRow>>(
        std::vector<VideoGridRow>{VideoGridRow{0, row1}}));

    open_card_menu("Episode One");
    CHECK(find_buttons("Mark as watched").size() == 1);
    auto reset_btn = find_buttons("Reset watch progress");
    REQUIRE(reset_btn.size() == 1);
    reset_btn[0].invoke_accessible_default_action();
    REQUIRE(mark_calls == 1);
    CHECK(marked_path == "/videos/ep1.mkv");
    CHECK_FALSE(marked_val);

    // Let the first context menu close animation settle before opening the second menu
    slint::cbindgen_private::slint_mock_elapsed_time(300);

    // 2. Unavailable card in History view -> "Remove from history" (no "Mark as watched")
    ui->set_active_nav_kind(PickerNavKind::History);
    VideoEntry gone = make_test_entry("m2", "/videos/deleted.mkv", "Deleted Show", 0.5f, false);
    gone.unavailable = true;
    gone.unavailable_reason = slint::SharedString("File not found");
    gone.watched = false;
    gone.resumable = false;
    row1->set_row_data(0, gone);

    open_card_menu("Deleted Show");
    CHECK(find_buttons("Mark as watched").empty());
    auto remove_btn = find_buttons("Remove from history");
    REQUIRE(remove_btn.size() == 1);
    remove_btn[0].invoke_accessible_default_action();
    REQUIRE(mark_calls == 2);
    CHECK(marked_path == "/videos/deleted.mkv");
    CHECK_FALSE(marked_val);

    ui->hide();
}
