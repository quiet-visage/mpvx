#include "support/slint_testing.hpp"
#include "app-window.h"
#include "app/picker_ui_controller.hpp"
#include "mpvx/core.hpp"

#include <private/slint_testing_internal.h>
#ifndef SLINT_FEATURE_EXPERIMENTAL
#    define SLINT_FEATURE_EXPERIMENTAL  // prebuilt Slint gates ElementHandle behind this
#endif
#include <slint-testing.h>

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

VideoEntry make_test_entry(std::string id, std::string path, std::string title, float progress, bool resumable = false) {
    VideoEntry e{};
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

// A folder view of `count` videos whose cache keys start at `first_key`.
std::shared_ptr<mpvx::LibraryViewSnapshot> folder_snapshot(std::string_view folder, uint64_t first_key, size_t count) {
    auto s = std::make_shared<mpvx::LibraryViewSnapshot>();
    s->nav_kind = mpvx::LibraryNavKind::Folder;
    s->shelves_complete = true;
    s->current_folder_path = s->arena.intern(folder);
    for (size_t i = 0; i < count; ++i) {
        mpvx::ScannedVideoItem item;
        item.cache_key = first_key + i;
        item.id_hex = s->arena.intern(std::format("{:016x}", item.cache_key));
        item.path = s->arena.intern(std::format("{}/{}.mkv", folder, i));
        item.title = s->arena.intern(std::format("video {}", i));
        s->direct_videos.push_back(item);
    }
    return s;
}

std::vector<mpvx::ThumbnailUpdate> thumbnails_for(uint64_t first_key, size_t count) {
    std::vector<mpvx::ThumbnailUpdate> out;
    for (size_t i = 0; i < count; ++i) {
        mpvx::ThumbnailUpdate u;
        u.cache_key = first_key + i;
        u.has_pixels = true;
        u.pixels = slint::SharedPixelBuffer<slint::Rgba8Pixel>(4, 4);
        u.has_bleed = true;
        u.bleed = slint::SharedPixelBuffer<slint::Rgba8Pixel>(4, 4);
        out.push_back(std::move(u));
    }
    return out;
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

TEST_CASE("Picker keeps the thumbnails on screen and a bounded number of others", "[ui][picker][memory]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    mpvx::app::PickerUiController picker(ui);
    std::vector<std::string> requested;
    ui->on_picker_request_thumbnail([&](slint::SharedString, slint::SharedString path) { requested.emplace_back(path); });
    constexpr size_t kCap = mpvx::app::PickerUiController::kOffscreenThumbnailCapacity;
    constexpr size_t kCols = 4;  // the controller's default
    auto entry = [&](size_t i) { return *ui->get_picker_direct_video_rows()->row_data(i / kCols)->items->row_data(i % kCols); };
    auto with_image = [&](size_t count) {
        size_t n = 0;
        for (size_t i = 0; i < count; ++i) n += entry(i).has_thumbnail ? 1u : 0u;
        return n;
    };

    SECTION("across folders") {
        constexpr size_t kPerFolder = 50;
        for (uint64_t f = 0; f < 10; ++f) {
            picker.apply_snapshot(folder_snapshot(std::format("/v/{}", f), 1 + f * kPerFolder, kPerFolder));
            picker.apply_thumbnail_updates(thumbnails_for(1 + f * kPerFolder, kPerFolder));
            REQUIRE(picker.cached_thumbnail_count() <= kCap + kPerFolder);
            REQUIRE(with_image(kPerFolder) == kPerFolder);  // a small folder is kept whole
        }
        // The folder just left is still cached, with its bleed.
        picker.apply_snapshot(folder_snapshot("/v/8", 1 + 8 * kPerFolder, kPerFolder));
        REQUIRE(entry(0).has_thumbnail);
        REQUIRE(entry(0).has_bleed);
        // One left long ago is not: its cards have to ask again.
        const int before = entry(0).thumb_request;
        picker.apply_snapshot(folder_snapshot("/v/0", 1, kPerFolder));
        REQUIRE_FALSE(entry(0).has_thumbnail);
        REQUIRE(entry(0).thumb_request != before);
    }

    SECTION("within a folder of 1000 videos") {
        constexpr size_t kVideos = 1000;
        picker.apply_snapshot(folder_snapshot("/v/big", 1, kVideos));
        picker.set_grid_rows_in_view(0, 4);
        picker.apply_thumbnail_updates(thumbnails_for(1, kVideos));
        constexpr size_t kTop = (4 + 1 + 2) * kCols;  // rows 0-4 and the margin below
        REQUIRE(picker.cached_thumbnail_count() == kTop + kCap);
        REQUIRE(with_image(kVideos) == kTop + kCap);  // dropped ones left the model too
        REQUIRE(with_image(kTop) == kTop);

        // Scroll to rows 100-104: exactly their missing thumbnails (with the margin) are asked for.
        requested.clear();
        picker.set_grid_rows_in_view(100, 104);
        std::vector<std::string> expected;
        for (size_t i = 98 * kCols; i < 107 * kCols; ++i) expected.push_back(std::format("/v/big/{}.mkv", i));
        REQUIRE(requested == expected);
        requested.clear();
        picker.apply_thumbnail_updates(thumbnails_for(1 + 98 * kCols, 9 * kCols));
        REQUIRE(entry(100 * kCols).has_thumbnail);
        REQUIRE(entry(100 * kCols).has_bleed);
        REQUIRE(picker.cached_thumbnail_count() == 9 * kCols + kCap);
        REQUIRE(entry(0).has_thumbnail);  // shown before, so kept over those never shown
        REQUIRE(requested.empty());       // dropping others asks for nothing

        picker.drop_offscreen_thumbnails();
        REQUIRE(picker.cached_thumbnail_count() == 9 * kCols);
        REQUIRE(with_image(kVideos) == 9 * kCols);
        REQUIRE(entry(100 * kCols).has_thumbnail);
        REQUIRE(requested.empty());
    }

    SECTION("late results of a view already left") {
        picker.apply_snapshot(folder_snapshot("/v/a", 1, 8));
        picker.apply_thumbnail_updates(thumbnails_for(1, 8));
        picker.apply_thumbnail_updates(thumbnails_for(50'000, 3 * kCap));
        REQUIRE(picker.cached_thumbnail_count() == 8 + kCap);
        REQUIRE(with_image(8) == 8);
    }

    SECTION("shelves") {
        constexpr size_t kShelves = 30;
        constexpr size_t kItems = 20;
        auto snap = folder_snapshot("/v", 1, 0);
        for (size_t k = 0; k < kShelves; ++k) {
            mpvx::ScannedShelf shelf;
            shelf.folder_path = snap->arena.intern(std::format("/v/s{}", k));
            for (size_t i = 0; i < kItems; ++i) {
                mpvx::ScannedVideoItem item;
                item.cache_key = 1 + k * kItems + i;
                item.id_hex = snap->arena.intern(std::format("{:016x}", item.cache_key));
                item.path = snap->arena.intern(std::format("/v/s{}/{}.mkv", k, i));
                shelf.items.push_back(item);
            }
            snap->shelves.push_back(std::move(shelf));
        }
        picker.set_shelf_in_view(0, true);
        picker.set_shelf_in_view(1, true);
        picker.apply_snapshot(snap);
        picker.apply_thumbnail_updates(thumbnails_for(1, kShelves * kItems));
        REQUIRE(picker.cached_thumbnail_count() == 2 * kItems + kCap);
        auto shelf_entry = [&](size_t k, size_t i) { return *ui->get_picker_shelves()->row_data(k)->items->row_data(i); };
        REQUIRE(shelf_entry(1, kItems - 1).has_thumbnail);
        REQUIRE_FALSE(shelf_entry(5, 0).has_thumbnail);

        requested.clear();
        picker.set_shelf_in_view(5, true);
        REQUIRE(requested.size() == kItems);
        REQUIRE(requested.front() == "/v/s5/0.mkv");
    }
}

TEST_CASE("The library window reports which cards are on screen", "[ui][picker][memory]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    ui->set_view_mode(AppViewMode::Picker);
    ui->window().set_size(slint::LogicalSize({1280.0f, 720.0f}));
    mpvx::app::PickerUiController picker(ui);
    std::pair<int, int> rows{-2, -2};
    std::vector<int> shelves_in_view(12, -1);
    ui->on_picker_grid_rows_in_view_changed([&](int first, int last) { rows = {first, last}; });
    ui->on_picker_shelf_in_view_changed([&](int i, bool in_view) { shelves_in_view.at(static_cast<size_t>(i)) = in_view ? 1 : 0; });
    ui->show();
    auto settle = [&] {
        // Finding elements instantiates the repeaters; changed handlers run with the timers.
        for (int i = 0; i < 3; ++i) {
            (void)slint::testing::ElementHandle::find_by_accessible_label(ui, "0");
            slint::cbindgen_private::slint_mock_elapsed_time(300);
        }
    };
    auto scroll = [&](float dy) {
        ui->window().dispatch_pointer_scroll_event(slint::LogicalPosition({900.f, 500.f}), 0.f, dy);
        settle();
    };

    // Every grid card that is really on screen is in the reported range, which is not much larger.
    auto check_range = [&](int videos) {
        INFO("reported rows " << rows.first << ".." << rows.second);
        int top = videos;
        int bottom = -1;
        slint::testing::ElementHandle::visit_elements(ui, [&](const slint::testing::ElementHandle& e) {
            const auto label = e.accessible_label();
            if (!label || !std::string_view(*label).starts_with("video ")) return;
            const auto y = e.absolute_position().y;
            if (y + e.size().height <= 0.f || y >= 720.f) return;
            const int row = std::stoi(std::string(std::string_view(*label).substr(6))) / 4;
            top = std::min(top, row);
            bottom = std::max(bottom, row);
        });
        INFO("rows on screen " << top << ".." << bottom);
        REQUIRE(bottom >= 0);
        CHECK(rows.first <= top);
        CHECK(rows.second >= bottom);
        CHECK(rows.first >= top - 3);
        CHECK(rows.second <= bottom + 3);
        return std::pair{top, bottom};
    };

    SECTION("grid") {
        picker.apply_snapshot(folder_snapshot("/v/big", 1, 1000));
        settle();
        check_range(1000);
        for (const int row : {100, 40, 249, 3, 120}) {
            ui->set_picker_grid_scroll_row(row);
            ui->set_picker_grid_scroll_serial(ui->get_picker_grid_scroll_serial() + 1);
            settle();
            check_range(1000);
        }
        for (int i = 0; i < 12; ++i) {
            scroll(i < 6 ? -500.f : 700.f);
            check_range(1000);
        }
        // A shorter folder: never a row that doesn't exist.
        picker.apply_snapshot(folder_snapshot("/v/small", 5001, 8));
        settle();
        check_range(8);
        CHECK(rows == std::pair<int, int>{0, 1});
    }

    SECTION("folder with subfolders") {
        auto snap = folder_snapshot("/v", 1, 200);
        for (size_t k = 0; k < shelves_in_view.size(); ++k) {
            mpvx::ScannedShelf shelf;
            shelf.folder_path = snap->arena.intern(std::format("/v/s{}", k));
            mpvx::ScannedVideoItem item;
            item.cache_key = 9000 + k;
            item.id_hex = snap->arena.intern(std::format("{:016x}", item.cache_key));
            item.path = snap->arena.intern(std::format("/v/s{}/x.mkv", k));
            shelf.items.push_back(item);
            snap->shelves.push_back(std::move(shelf));
        }
        picker.apply_snapshot(snap);
        settle();
        check_range(200);
        CHECK(shelves_in_view.front() == 0);
        CHECK(shelves_in_view.back() == 0);
        scroll(-3000.f);
        CHECK(check_range(200).first > 5);
        scroll(-1'000'000.f);
        CHECK(rows.second == -1);  // only shelves at the bottom
        CHECK(shelves_in_view.front() == 0);
        CHECK(shelves_in_view.back() == 1);
    }
    ui->hide();
}

TEST_CASE("Picker controller does not keep the window alive", "[ui][picker][memory]") {
    ensure_slint_testing_backend();
    std::optional<slint::ComponentHandle<MainWindow>> ui = MainWindow::create();
    const slint::ComponentWeakHandle<MainWindow> weak(*ui);
    auto picker = std::make_shared<mpvx::app::PickerUiController>(*ui);
    (*ui)->on_picker_focus_hero([picker]() { picker->focus_hero(); });  // as app_run.cpp does
    ui.reset();
    REQUIRE_FALSE(weak.lock().has_value());

    // An event posted before the window closed may still arrive.
    picker->apply_snapshot(folder_snapshot("/v", 1, 3));
    picker->apply_thumbnail_updates(thumbnails_for(1, 3));
    picker->apply_hero_still(0, slint::SharedPixelBuffer<slint::Rgba8Pixel>(4, 4));
}
