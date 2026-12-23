// What plugins learn from the real player (docs/plugin-system-spec.md §5.4, §5.6).
#include "mpvx/player.hpp"
#include "plugin/player_watch.hpp"
#include "support/media_util.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

using namespace mpvx;
using namespace mpvx::plugin;
using namespace mpvx::test;
using namespace std::chrono_literals;

TEST_CASE("Media state: a new file never comes with details of the one before", "[plugin][player][media]") {
    TempDir tmp("media-state");
    const auto a = write_wav(tmp.path / "a.wav", 4);
    const auto b = write_wav(tmp.path / "b.wav", 4);  // the same length: mpv doesn't report it again
    const auto c = write_wav(tmp.path / "c.wav", 7);
    const auto chapters_a = write_chapters(tmp.path / "a.txt", {{0, "Opening A"}, {1, ""}}, 4);
    const auto chapters_c = write_chapters(tmp.path / "c.txt", {{0, "Opening C"}, {2, "Two"}, {3, "Three"}}, 7);

    Player player;
    REQUIRE(start_silent_player(player));
    std::mutex mu;
    std::vector<std::string> wrong;
    std::atomic<int> seen{0};
    const auto check = [&](const MediaState& s) {
        if (s.load == 0) return;
        ++seen;
        const bool is_a = s.path == a.string();
        const bool is_c = s.path == c.string();
        const std::size_t chapters = is_a ? 2 : is_c ? 3 : 0;
        const bool good = s.title == std::filesystem::path(s.path).filename() && std::abs(s.duration - (is_c ? 7.0 : 4.0)) < 0.1 &&
                          s.chapters.size() == chapters && s.tracks.size() == 1 && s.chapter < static_cast<int>(std::max<std::size_t>(chapters, 1)) &&
                          (chapters == 0 || s.chapters[0].title == (is_a ? "Opening A" : "Opening C"));
        if (!good) {
            std::lock_guard lock(mu);
            wrong.push_back(std::format("{}: \"{}\", {} s, {} chapters, chapter {}, {} tracks", s.path, s.title, s.duration, s.chapters.size(), s.chapter, s.tracks.size()));
        }
    };
    player.set_media_observer([&] { check(player.media_state()); });
    std::jthread reader([&](const std::stop_token& stop) {
        while (!stop.stop_requested()) {
            check(player.media_state());
            std::this_thread::sleep_for(100us);  // the player needs the lock too
        }
    });
    const std::pair<std::filesystem::path, std::filesystem::path> files[]{{a, chapters_a}, {b, {}}, {c, chapters_c}};
    for (int i = 0; i < 30; ++i) {
        const auto& [file, chapters] = files[static_cast<std::size_t>(i * 7 % 3)];
        REQUIRE(player.set_property_async("chapters-file", chapters.string()));
        REQUIRE(player.load_file(file.string()));
        if (i % 4 == 0) continue;  // the next one comes before this one is open
        REQUIRE(wait_until([&] { return player.media_state().load == static_cast<std::uint64_t>(i) + 1; }));
    }
    reader.request_stop();
    reader.join();
    player.set_media_observer({});
    player.shutdown();
    INFO((wrong.empty() ? "" : wrong.front()));
    REQUIRE(wrong.empty());
    REQUIRE(seen > 20);
}

TEST_CASE("Media state: events of a session with the real player", "[plugin][player][media]") {
    TempDir tmp("media-events");
    const auto a = write_wav(tmp.path / "a.wav", 3);
    const auto b = write_wav(tmp.path / "b.wav", 1);
    Player player;
    REQUIRE(start_silent_player(player));
    REQUIRE(player.set_property_async("chapters-file", write_chapters(tmp.path / "c.txt", {{0, "Opening"}, {2, ""}}, 3).string()));

    std::mutex mu;
    PlayerWatch watch;
    std::vector<PlayerWatch::Out> events;
    const auto look = [&] {
        std::lock_guard lock(mu);
        for (auto& e : watch.update(player.media_state(), std::chrono::steady_clock::now())) events.push_back(std::move(e));
    };
    player.set_media_observer(look);
    // Waits for an event that contains all of `parts`.
    const auto expect = [&](PlayerEvent kind, std::vector<std::string> parts) {
        const bool came = wait_until([&] {
            std::lock_guard lock(mu);
            return std::ranges::any_of(events, [&](const PlayerWatch::Out& e) {
                return e.event == kind && std::ranges::all_of(parts, [&](const std::string& p) { return e.params.contains(p); });
            });
        });
        std::lock_guard lock(mu);
        std::string all;
        for (const auto& e : events) all += std::string(event_name(e.event)) + " " + e.params + "\n";
        if (!came) UNSCOPED_INFO("events:\n" << all << "position " << player.media_state().position);
        return came;
    };

    REQUIRE(player.load_file(a.string()));
    REQUIRE(expect(PlayerEvent::File, {R"("load":1)", R"("title":"a.wav")", R"("remote":false)"}));
    REQUIRE(expect(PlayerEvent::Chapter, {R"("index":0,"title":"Opening","start":0,"end":2})"}));
    REQUIRE(player.pause());
    REQUIRE(expect(PlayerEvent::Clock, {R"("paused":true)"}));
    REQUIRE(player.seek(2.5, true));
    REQUIRE(expect(PlayerEvent::Chapter, {R"("index":1,"title":"","start":2,)"}));
    // Where it went, not where it was. mpv subtracts what the sound output still holds, up to 0.2 s.
    REQUIRE(expect(PlayerEvent::Clock, {R"("position":2.)", R"("buffering":false)"}));
    REQUIRE(player.set_speed(2.0));
    REQUIRE(expect(PlayerEvent::Clock, {R"("speed":2)"}));
    REQUIRE(player.play());
    REQUIRE(expect(PlayerEvent::Ended, {R"({"load":1,"reason":"eof"})"}));

    REQUIRE(player.load_file(b.string()));
    REQUIRE(expect(PlayerEvent::File, {R"("load":2)", R"("title":"b.wav")"}));
    REQUIRE(player.pause());
    REQUIRE(player.load_file(a.string()));
    REQUIRE(expect(PlayerEvent::Ended, {R"({"load":2,"reason":"replaced"})"}));
    REQUIRE(expect(PlayerEvent::File, {R"("load":3)"}));
    REQUIRE(player.stop());
    REQUIRE(expect(PlayerEvent::Ended, {R"({"load":3,"reason":"stopped"})"}));
    REQUIRE(expect(PlayerEvent::File, {R"({"load":null})"}));
    REQUIRE(player.load_file((tmp.path / "missing.wav").string()));
    REQUIRE(wait_until([&] { return player.media_state().ends == 4; }));
    REQUIRE(player.media_state().ended == MediaEnd::Error);
    player.set_media_observer({});
    player.shutdown();
    std::lock_guard lock(mu);
    REQUIRE(std::ranges::count(events, PlayerEvent::Ended, &PlayerWatch::Out::event) == 3);  // the missing file was never open
    REQUIRE(events.back().params == R"({"load":null})");
}
