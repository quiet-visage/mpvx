// Draws the "Get plugins" dialog with sample plugins into image files, to look at it without a list of plugins,
// without the internet and without a window:
//   MPVX_PICTURES=<folder> mpvx_tests "[.pictures]"
// An avatar.png in the folder is used as the picture of the repository's owner.
#include "support/plugin_ui.hpp"

#include <slint-platform.h>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace mpvx;
using namespace std::chrono_literals;
using plugin::PluginState;

namespace {

struct Canvas : slint::platform::WindowAdapter {
    slint::platform::SoftwareRenderer drawing{slint::platform::SoftwareRenderer::RepaintBufferType::NewBuffer};
    slint::PhysicalSize pixels = slint::PhysicalSize({1280, 800});
    slint::PhysicalSize size() override { return pixels; }
    slint::platform::AbstractRenderer& renderer() override { return drawing; }
};

struct Platform : slint::platform::Platform {
    Canvas* canvas{nullptr};
    std::deque<Task> tasks;
    std::unique_ptr<slint::platform::WindowAdapter> create_window_adapter() override {
        auto made = std::make_unique<Canvas>();
        canvas = made.get();
        return made;
    }
    void run_in_event_loop(Task task) override { tasks.push_back(std::move(task)); }
    // Until animations and delayed requests are over.
    void settle() {
        for (const auto end = std::chrono::steady_clock::now() + 700ms; std::chrono::steady_clock::now() < end;) {
            slint::platform::update_timers_and_animations();
            while (!tasks.empty()) {
                Task task = std::move(tasks.front());
                tasks.pop_front();
                std::move(task).run();
            }
        }
    }
};

} // namespace

TEST_CASE("Pictures of the \"Get plugins\" dialog", "[.pictures]") {
    const char* const out = std::getenv("MPVX_PICTURES");
    if (!out) SKIP("MPVX_PICTURES isn't set");
    const std::filesystem::path folder(out);
    auto made = std::make_unique<Platform>();
    Platform& platform = *made;
    slint::platform::set_platform(std::move(made));
    slint_has_other_platform = true;

    test::PluginsHarness h({test::view("gdrive", PluginState::Ready), test::view("mcp", PluginState::Stopped)});
    const auto& g = h.ui->global<PluginUi>();
    const auto draw = [&](const std::string& name, std::uint32_t width, std::uint32_t height) {
        platform.canvas->pixels = slint::PhysicalSize({width, height});
        platform.canvas->window().dispatch_resize_event(slint::LogicalSize({static_cast<float>(width), static_cast<float>(height)}));
        platform.settle();
        std::vector<slint::Rgb8Pixel> image(std::size_t{width} * height);
        platform.canvas->drawing.render(std::span(image), width);
        std::ofstream file(folder / (name + ".ppm"), std::ios::binary);
        file << std::format("P6 {} {} 255\n", width, height);
        for (const slint::Rgb8Pixel& p : image) file << static_cast<char>(p.r) << static_cast<char>(p.g) << static_cast<char>(p.b);
        REQUIRE(file.flush().good());
    };

    h.ui->global<Theme>().set_reduce_transparency(true);  // there is no blur here
    for (const auto& [theme, appearance] : {std::pair("dark", 1), std::pair("light", 2)}) {
        h.ui->global<Theme>().set_appearance(appearance);
        h.host->store = {};
        h.host->store.problem = "The list of plugins isn't signed by mpvx's developers.";
        h.ctrl->refresh();
        draw(std::format("{}-page", theme), 1280, 800);
        draw(std::format("{}-page", theme), 1280, 800);  // Settings opens once something has been drawn
        g.invoke_open_store();
        draw(std::format("{}-no-list", theme), 1280, 800);

        h.host->store.problem.clear();
        h.host->store.installed = {{"gdrive", "Google Drive", "Play and save videos in Google Drive.", "quiet-visage/mpvx-plugin-gdrive", "", true}};
        h.host->store.available = {{"mcp-server", "MCP", "Let AI assistants control mpvx.", "quiet-visage/mpvx-plugin-mcp", "1.0.0", true}};
        h.ctrl->refresh();
        g.invoke_select_plugin(0);
        draw(std::format("{}-few", theme), 1280, 800);
        for (const char* name : {"Anime upscaling", "Auto Skip", "Bilingual Audio", "Bookmarks", "Cinema Mode", "Discord Status", "Frame Export", "Jellyfin",
                                 "Lyrics", "Notes", "Sleep Timer", "A name that is as long as names of plugins can be"}) {
            const std::string id = "plugin-" + std::to_string(h.host->store.available.size());
            h.host->store.available.push_back({id, name, "Applies shaders to videos while they play, for sharper lines at large sizes.", "someone/" + id, "0.4.1", false});
        }
        h.ctrl->refresh();
        draw(std::format("{}-list", theme), 1280, 800);
        g.invoke_select_plugin(4);
        platform.settle();
        REQUIRE_FALSE(h.host->repository_questions.empty());
        plugin::RepositoryInfo info{"mpvx-upscaling", "someone", "Shaders for real-time upscaling, packed for mpvx", "JavaScript", 27, 2, 2,
                                    std::chrono::sys_days(std::chrono::year(2026) / 7 / 4), {}};
        if (std::filesystem::exists(folder / "avatar.png")) info.avatar = folder / "avatar.png";
        h.host->repository_questions.back()(info);
        draw(std::format("{}-selected", theme), 1280, 800);
        draw(std::format("{}-small", theme), 640, 360);
        g.invoke_select_plugin(13);
        draw(std::format("{}-last", theme), 640, 360);
        g.invoke_close_store();
    }
}
