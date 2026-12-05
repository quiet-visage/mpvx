// Headless UI tests for docs/glass-visual-language-ui-spec.md §17 (same harness as
// test_picker_ui.cpp): dual-polarity tokens, glass gating, shared card/grid geometry and the
// hero stage visibility rules.

#include "app-window.h"

#include <private/slint_testing_internal.h>
#ifndef SLINT_FEATURE_EXPERIMENTAL
#    define SLINT_FEATURE_EXPERIMENTAL
#endif
#include <slint-testing.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <memory>
#include <string>

namespace {

void ensure_slint_testing_backend() {
    static const bool initialized = []() {
        slint::cbindgen_private::slint_testing_init_backend();
        return true;
    }();
    (void)initialized;
}

bool same_color(slint::Color a, uint32_t rgb) {
    return a.red() == ((rgb >> 16) & 0xFF) && a.green() == ((rgb >> 8) & 0xFF) && a.blue() == (rgb & 0xFF);
}

VideoEntry make_entry(std::string id, std::string title, float progress) {
    VideoEntry e;
    e.id = slint::SharedString(id);
    e.path = slint::SharedString("/videos/" + id + ".mkv");
    e.title = slint::SharedString(title);
    e.subtitle = slint::SharedString("12:00 left");
    e.duration_text = slint::SharedString("42:10");
    e.duration_sec = 2530.0f;
    e.progress = progress;
    e.resumable = (progress >= 0.05f && progress < 0.95f);
    e.res_label = slint::SharedString("1080p");
    e.codec_label = slint::SharedString("HEVC");
    return e;
}

} // namespace

TEST_CASE("Appearance flips surface tokens live; media chrome never flips", "[ui][glass]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    auto& theme = ui->global<Theme>();

    theme.set_appearance(1);  // dark
    CHECK(theme.get_dark());
    CHECK(same_color(theme.get_canvas_bg(), 0x07080b));
    const slint::Color media_dark = theme.get_media_canvas();

    theme.set_appearance(2);  // light
    CHECK_FALSE(theme.get_dark());
    CHECK(same_color(theme.get_canvas_bg(), 0xf5f2ec));
    CHECK(same_color(theme.get_text_primary(), 0x1c1917));
    // Over-video chrome keeps dark polarity (§4.3).
    CHECK(theme.get_media_canvas() == media_dark);
    CHECK(same_color(theme.get_media_text(), 0xf8fafc));
    // Legacy names follow the new system: no indigo active state (§8.1).
    CHECK(theme.get_popover_item_active() == theme.get_glass_raised());
}

TEST_CASE("Builtin dark and light theme presets switch live per polarity", "[ui][glass][themes]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    auto& theme = ui->global<Theme>();
    const auto& presets = ui->global<ThemePresets>();

    REQUIRE(presets.get_dark_count() == 5);
    REQUIRE(presets.get_light_count() == 5);

    // Every preset has a non-empty name and matching polarity flag.
    for (int i = 0; i < presets.get_dark_count(); ++i) {
        const auto p = presets.invoke_dark_palette(i);
        CHECK_FALSE(std::string(p.name).empty());
        CHECK(p.is_dark);
    }
    for (int i = 0; i < presets.get_light_count(); ++i) {
        const auto p = presets.invoke_light_palette(i);
        CHECK_FALSE(std::string(p.name).empty());
        CHECK_FALSE(p.is_dark);
    }

    // Dark polarity follows dark-theme and ignores light-theme.
    theme.set_appearance(1);  // dark
    theme.set_dark_theme(2);  // Nord
    theme.set_light_theme(3); // Solarized Light
    CHECK(same_color(theme.get_canvas_bg(), 0x242933));
    CHECK(same_color(theme.get_accent(), 0x88c0d0));
    CHECK(same_color(theme.get_text_on_accent(), 0x1d222a));

    // Switching polarity to light activates Solarized Light immediately; media chrome stays dark.
    theme.set_appearance(2);  // light
    CHECK(same_color(theme.get_canvas_bg(), 0xfdf6e3));
    CHECK(same_color(theme.get_accent(), 0x268bd2));
    CHECK(same_color(theme.get_text_on_accent(), 0xffffff));
    CHECK(same_color(theme.get_media_canvas(), 0x000000));
    CHECK(same_color(theme.get_media_text(), 0xf8fafc));
}

TEST_CASE("Glass is gated by render tier and Reduce transparency", "[ui][glass]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    auto& theme = ui->global<Theme>();

    CHECK(theme.get_render_tier() == 0);
    CHECK_FALSE(theme.get_glass());           // unknown tier: solid chrome until confirmed
    theme.set_render_tier(1);
    CHECK(theme.get_glass());
    CHECK(theme.get_glass_blur() == Catch::Approx(24.0f));
    CHECK(theme.get_chrome_fill() == theme.get_glass_chrome());
    theme.set_reduce_transparency(true);
    CHECK_FALSE(theme.get_glass());
    CHECK(theme.get_chrome_fill() == theme.get_glass_chrome_solid());
    theme.set_reduce_transparency(false);
    theme.set_render_tier(2);                 // Skia CPU raster: blur only if allowed
    CHECK_FALSE(theme.get_glass());
    CHECK_FALSE(theme.get_animate_ambient());
    theme.set_cpu_blur_allowed(true);
    CHECK(theme.get_glass());
    theme.set_render_tier(3);                 // Slint software
    CHECK_FALSE(theme.get_glass());
}

TEST_CASE("Concentric card geometry is one formula", "[ui][glass][grid]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    auto& theme = ui->global<Theme>();
    CHECK(theme.get_card_radius_inner() == Catch::Approx(theme.get_card_radius_outer() - theme.get_card_pad()));
    const float w = 240.0f;
    const float expect = 2 * theme.get_card_pad() + (w - 2 * theme.get_card_pad()) * 9.0f / 16.0f + theme.get_card_meta_height();
    CHECK(theme.invoke_card_height(w) == Catch::Approx(expect));
}

TEST_CASE("Grid model never overflows or leaves slack (§10.7 G2)", "[ui][glass][grid]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    auto& theme = ui->global<Theme>();
    const float gap = theme.get_card_gap();
    for (float avail = 100.0f; avail <= 2600.0f; avail += 7.0f) {
        INFO("avail=" << avail);
        const int cols = theme.invoke_grid_cols(avail);
        REQUIRE(cols >= 1);
        REQUIRE(cols <= theme.get_grid_max_cols());  // capped for cinematic artwork
        const float cw = theme.invoke_card_width(avail, cols);
        CHECK(cols * cw + (cols - 1) * gap == Catch::Approx(avail).margin(0.01));
        if (cols > 1) CHECK(cw >= theme.get_card_min_w() - 0.01f);
    }
}

TEST_CASE("Hero stage: Home without Continue Watching or shelves still shows it (§14 E18)", "[ui][glass][hero]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    ui->set_view_mode(AppViewMode::Picker);
    ui->set_active_nav_kind(PickerNavKind::Home);
    auto hero = std::make_shared<slint::VectorModel<VideoEntry>>();
    hero->push_back(make_entry("a1", "The Expanse", 0.4f));
    ui->set_picker_hero(hero);
    ui->window().set_size(slint::LogicalSize({1280.0f, 720.0f}));
    ui->show();

    auto find = [&](std::string_view label) {
        return slint::testing::ElementHandle::find_by_accessible_label(ui, label);
    };
    CHECK(find("Continue watching The Expanse").size() == 1);

    // Search collapses the hero; other sections hide it too.
    ui->set_picker_search_query("exp");
    CHECK(find("Continue watching The Expanse").empty());
    ui->set_picker_search_query("");
    ui->set_active_nav_kind(PickerNavKind::Recent);
    CHECK(find("Continue watching The Expanse").empty());
    ui->hide();
}
