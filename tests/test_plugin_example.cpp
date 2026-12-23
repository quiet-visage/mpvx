// The example plugin with the real player (docs/plugin-system-spec.md §15, §19.2).
#include "app/plugin_bridge.hpp"
#include "mpvx/player.hpp"
#include "mpvx/plugin.hpp"
#include "support/media_util.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

using namespace mpvx;
using namespace mpvx::test;
using namespace std::chrono_literals;

TEST_CASE("Chapter Skipper: jumps past Opening, and not again after seeking back", "[plugin][host][media]") {
    const bool isolated = GENERATE(false, true);
    TempDir tmp("chapter-skipper");
    auto player = std::make_shared<Player>();
    REQUIRE(start_silent_player(*player));

    plugin::HostOptions options;
    options.state_dir = tmp.path / "state";
    options.cache_dir = tmp.path / "cache";
    options.data_dir = tmp.path / "data";
    options.runtime_dir = tmp.path / "run";
    options.launcher = MPVX_PLUGIN_LAUNCH;
    options.dev = plugin::DevPlugin{MPVX_EXAMPLES "/plugins/chapter-skipper", isolated};
    std::string messages;
    std::mutex mu;
    options.trace = [&](std::string_view line) { std::lock_guard lock(mu); messages += std::string(line) + "\n"; };
    plugin::AppBridge bridge;
    app::bridge_player(bridge, player);
    const auto host = plugin::PluginHost::create(options, std::move(bridge));
    player->set_media_observer([host] { host->media_changed(); });
    host->app_ready();

    // 20 s of silence: Opening from 0 to 8, then two ordinary chapters.
    REQUIRE(player->set_property_async("chapters-file", write_chapters(tmp.path / "c.txt", {{0, "Opening"}, {8, "Part A"}, {14, "The Offending Part"}}, 20).string()));
    REQUIRE(player->load_file(write_wav(tmp.path / "a.wav", 20).string()));
    const auto state = [&] { return host->plugins().empty() ? plugin::PluginState::Stopped : host->plugins().front().state; };
    REQUIRE(wait_until([&] { return state() == plugin::PluginState::Ready || state() == plugin::PluginState::Blocked; }));  // it starts with the first file
    const bool blocked = state() == plugin::PluginState::Blocked;
    if (!blocked) {
        const bool skipped = wait_until([&] { return player->time_pos() >= 8.0; }, 5s);
        {
            std::lock_guard lock(mu);
            INFO(messages);
            REQUIRE(skipped);
        }
        REQUIRE(player->time_pos() < 12.0);
        // Back into it: it plays now.
        REQUIRE(player->seek(1.0, true));
        REQUIRE(wait_until([&] { return player->time_pos() < 3.0; }));
        std::this_thread::sleep_for(700ms);
        REQUIRE(player->time_pos() < 5.0);
        REQUIRE(player->time_pos() > 1.0);
        // The same video opened again is a new one.
        REQUIRE(player->load_file((tmp.path / "a.wav").string()));
        REQUIRE(wait_until([&] { return player->time_pos() >= 8.0; }, 5s));
    }
    player->set_media_observer({});
    host->begin_shutdown();
    player->shutdown();
    host->shutdown();
    std::lock_guard lock(mu);
    if (blocked) SKIP("bwrap can't isolate plugins on this system: " << host->plugins().front().message);
    INFO(messages);
    REQUIRE(messages.contains(R"(chapter-skipper ← {"jsonrpc":"2.0","method":"player.seek","params":{"to":8,"load":1}})"));
}
