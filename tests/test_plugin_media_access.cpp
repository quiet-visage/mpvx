// A plugin that reads the playing video and adds subtitles, with the real player and library
// (docs/plugin-system-spec.md §10.6, §10.7, §20 Phase 3).
#include "app/plugin_bridge.hpp"
#include "mpvx/library.hpp"
#include "mpvx/player.hpp"
#include "mpvx/plugin.hpp"
#include "support/fake_github.hpp"
#include "support/media_util.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string>

using namespace mpvx;
using namespace mpvx::test;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

TEST_CASE("Media access: a checksum of the playing video, and a subtitle track", "[plugin][host][media]") {
    const bool isolated = GENERATE(false, true);
    TempDir tmp("media-access");
    const fs::path folder = tmp.path / "plugin";
    fs::create_directories(folder);
    fs::copy_file(MPVX_MEDIA_PLUGIN, folder / "main.py");
    std::ofstream(folder / "mpvx-plugin.json")
        << R"({"id":"foo","name":"Foo","version":"1.0.0","protocol":1,"run":{"runtime":"python3","entry":"main.py"},"activation":["player"],"permissions":["player.observe","player.read_file","player.add_subtitles"]})";

    auto player = std::make_shared<Player>();
    REQUIRE(start_silent_player(*player));
    const auto library = std::make_shared<LibraryService>();
    library->initialize({}, {tmp.path.string()}, tmp.path / "library-state", tmp.path / "library-cache", false);

    plugin::HostOptions options;
    options.state_dir = tmp.path / "state";
    options.cache_dir = tmp.path / "cache";
    options.data_dir = tmp.path / "data";
    options.runtime_dir = tmp.path / "run";
    options.launcher = MPVX_PLUGIN_LAUNCH;
    options.dev = plugin::DevPlugin{folder, isolated};
    plugin::AppBridge bridge;
    app::bridge_player(bridge, player);
    app::bridge_library(bridge, library);
    const auto host = plugin::PluginHost::create(options, std::move(bridge));
    player->set_media_observer([host] { host->media_changed(); });
    host->app_ready();

    const fs::path video = write_wav(tmp.path / "a.wav", 150);  // more than one piece
    REQUIRE(fs::file_size(video) > (1u << 20));
    REQUIRE(player->load_file(video.string()));
    const auto state = [&] { return host->plugins().empty() ? plugin::PluginState::Stopped : host->plugins().front().state; };
    REQUIRE(wait_until([&] { return state() == plugin::PluginState::Ready || state() == plugin::PluginState::Blocked; }));
    const bool blocked = state() == plugin::PluginState::Blocked;
    if (!blocked) {
        const fs::path result = options.state_dir / "plugins/foo/result";
        const std::string expected = std::format("{} {}\nadded\n-32005\n", sha256_hex(read_text(video)), fs::file_size(video));
        const bool finished = wait_until([&] { return read_text(result).size() >= expected.size(); });
        INFO(read_text(result));
        REQUIRE(finished);
        REQUIRE(read_text(result) == expected);

        const auto added = [&] {
            const auto tracks = player->tracks();
            const auto it = std::ranges::find(tracks, std::string("sub"), &MediaTrack::type);
            return it == tracks.end() ? MediaTrack{} : *it;
        };
        REQUIRE(wait_until([&] { return added().selected; }));
        REQUIRE(added().title == "English · Foo");
        REQUIRE(added().lang == "eng");
        const auto files = [&] {
            std::size_t n = 0;
            for (const auto& f : fs::recursive_directory_iterator(options.runtime_dir / ".subtitles")) n += f.is_regular_file() ? 1U : 0U;
            return n;
        };
        REQUIRE(files() == 1);
        REQUIRE(player->stop());
        REQUIRE(wait_until([&] { return files() == 0; }));
    }
    player->set_media_observer({});
    host->begin_shutdown();
    player->shutdown();
    host->shutdown();
    library->shutdown();
    if (blocked) SKIP("bwrap can't isolate plugins on this system: " << host->plugins().front().message);
}
