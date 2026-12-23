#include "mpvx/core.hpp"
#include "mpvx/player.hpp"
#include "mpvx/renderer.hpp"
#include "mpvx/watch_history.hpp"

#include <mpv/client.h>
#include <mpv/stream_cb.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

bool wait_mpv_prop_equals(mpv_handle* mpv, const char* prop, std::string_view expected) {
    for (int i = 0; i < 40; ++i) {
        char* val = mpv_get_property_string(mpv, prop);
        if (val != nullptr) {
            bool match = (std::string_view(val) == expected);
            mpv_free(val);
            if (match) return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

mpv_node make_int64_node(int64_t val) {
    mpv_node n{};
    n.format = MPV_FORMAT_INT64;
    n.u.int64 = val;
    return n;
}

mpv_node make_double_node(double val) {
    mpv_node n{};
    n.format = MPV_FORMAT_DOUBLE;
    n.u.double_ = val;
    return n;
}

mpv_node make_flag_node(bool val) {
    mpv_node n{};
    n.format = MPV_FORMAT_FLAG;
    n.u.flag = val ? 1 : 0;
    return n;
}

mpv_node make_string_node(const char* str) {
    mpv_node n{};
    n.format = MPV_FORMAT_STRING;
    n.u.string = const_cast<char*>(str);
    return n;
}

} // namespace

TEST_CASE("PlaybackState string conversions", "[core]") {
    REQUIRE(mpvx::playback_state_to_string(mpvx::PlaybackState::Idle) == "Idle");
    REQUIRE(mpvx::playback_state_to_string(mpvx::PlaybackState::Playing) == "Playing");
    REQUIRE(mpvx::playback_state_to_string(mpvx::PlaybackState::Paused) == "Paused");
}

TEST_CASE("Time readout formatting", "[core][time]") {
    REQUIRE(mpvx::format_timestamp(0.0) == "0:00");
    REQUIRE(mpvx::format_timestamp(65.0) == "1:05");
    REQUIRE(mpvx::format_timestamp(2582.0) == "43:02");
    REQUIRE(mpvx::format_timestamp(3725.0) == "1:02:05");
    REQUIRE(mpvx::format_timestamp(-12.5) == "0:00");
    REQUIRE(mpvx::format_timestamp(std::numeric_limits<double>::quiet_NaN()) == "0:00");
    REQUIRE(mpvx::format_time_readout(0.0, 2582.0) == "0:00 | 43:02");
    REQUIRE(mpvx::format_time_readout(65.0, 3725.0) == "1:05 | 1:02:05");
}

TEST_CASE("mpv_node track-list parser", "[player][tracks]") {
    // Build synthetic mpv_node tree: 1 video, 2 audio (en, ja), 2 sub (en selected, external srt)
    const char* keys_v[] = {"id", "type", "codec", "selected"};
    mpv_node vals_v[] = {
        make_int64_node(1),
        make_string_node("video"),
        make_string_node("hevc"),
        make_flag_node(true)
    };
    mpv_node_list map_v{4, vals_v, const_cast<char**>(keys_v)};

    const char* keys_a1[] = {"id", "type", "title", "lang", "codec", "selected"};
    mpv_node vals_a1[] = {
        make_int64_node(1),
        make_string_node("audio"),
        make_string_node("Surround 5.1"),
        make_string_node("en"),
        make_string_node("eac3"),
        make_flag_node(true)
    };
    mpv_node_list map_a1{6, vals_a1, const_cast<char**>(keys_a1)};

    const char* keys_a2[] = {"id", "type", "lang", "codec", "selected"};
    mpv_node vals_a2[] = {
        make_int64_node(2),
        make_string_node("audio"),
        make_string_node("ja"),
        make_string_node("flac"),
        make_flag_node(false)
    };
    mpv_node_list map_a2{5, vals_a2, const_cast<char**>(keys_a2)};

    const char* keys_s1[] = {"id", "type", "title", "lang", "codec", "selected", "external"};
    mpv_node vals_s1[] = {
        make_int64_node(1),
        make_string_node("sub"),
        make_string_node("Dialogue"),
        make_string_node("en"),
        make_string_node("ass"),
        make_flag_node(true),
        make_flag_node(false)
    };
    mpv_node_list map_s1{7, vals_s1, const_cast<char**>(keys_s1)};

    const char* keys_s2[] = {"id", "type", "codec", "selected", "external"};
    mpv_node vals_s2[] = {
        make_int64_node(2),
        make_string_node("sub"),
        make_string_node("subrip"),
        make_flag_node(false),
        make_flag_node(true)
    };
    mpv_node_list map_s2{5, vals_s2, const_cast<char**>(keys_s2)};

    mpv_node entries[5]{};
    entries[0].format = MPV_FORMAT_NODE_MAP;
    entries[0].u.list = &map_v;
    entries[1].format = MPV_FORMAT_NODE_MAP;
    entries[1].u.list = &map_a1;
    entries[2].format = MPV_FORMAT_NODE_MAP;
    entries[2].u.list = &map_a2;
    entries[3].format = MPV_FORMAT_NODE_MAP;
    entries[3].u.list = &map_s1;
    entries[4].format = MPV_FORMAT_NODE_MAP;
    entries[4].u.list = &map_s2;

    mpv_node_list root_list{5, entries, nullptr};
    mpv_node root_node{};
    root_node.format = MPV_FORMAT_NODE_ARRAY;
    root_node.u.list = &root_list;

    auto tracks = mpvx::parse_track_list_node(root_node);
    REQUIRE(tracks.size() == 5);

    REQUIRE(tracks[1].type == "audio");
    REQUIRE(tracks[1].id == 1);
    REQUIRE(tracks[1].selected == true);
    REQUIRE(tracks[1].display_label() == "Surround 5.1 (en) [eac3]");

    REQUIRE(tracks[2].type == "audio");
    REQUIRE(tracks[2].id == 2);
    REQUIRE(tracks[2].selected == false);
    REQUIRE(tracks[2].display_label() == "Track 2 (ja) [flac]");

    REQUIRE(tracks[3].type == "sub");
    REQUIRE(tracks[3].selected == true);
    REQUIRE(tracks[3].external == false);
    REQUIRE(tracks[3].display_label() == "Dialogue (en) [ass]");

    REQUIRE(tracks[4].type == "sub");
    REQUIRE(tracks[4].selected == false);
    REQUIRE(tracks[4].external == true);
    REQUIRE(tracks[4].display_label() == "Track 2 [subrip]");
}

TEST_CASE("mpv_node chapter-list parser", "[player][chapters]") {
    const char* keys_c1[] = {"title", "time"};
    mpv_node vals_c1[] = {
        make_string_node("Prologue"),
        make_double_node(0.0)
    };
    mpv_node_list map_c1{2, vals_c1, const_cast<char**>(keys_c1)};

    const char* keys_c2[] = {"title", "time"};
    mpv_node vals_c2[] = {
        make_string_node(""),
        make_double_node(142.5)
    };
    mpv_node_list map_c2{2, vals_c2, const_cast<char**>(keys_c2)};

    mpv_node entries[2]{};
    entries[0].format = MPV_FORMAT_NODE_MAP;
    entries[0].u.list = &map_c1;
    entries[1].format = MPV_FORMAT_NODE_MAP;
    entries[1].u.list = &map_c2;

    mpv_node_list root_list{2, entries, nullptr};
    mpv_node root_node{};
    root_node.format = MPV_FORMAT_NODE_ARRAY;
    root_node.u.list = &root_list;

    auto chapters = mpvx::parse_chapter_list_node(root_node);
    REQUIRE(chapters.size() == 2);
    REQUIRE(chapters[0].index == 0);
    REQUIRE(chapters[0].title == "Prologue");
    REQUIRE(chapters[0].time == Catch::Approx(0.0));

    REQUIRE(chapters[1].index == 1);
    REQUIRE(chapters[1].title == "Chapter 2");
    REQUIRE(chapters[1].time == Catch::Approx(142.5));
}

TEST_CASE("Player Lifecycle and Initial State", "[player]") {
    mpvx::Player player;
    REQUIRE(player.state() == mpvx::PlaybackState::Idle);
    REQUIRE(player.time_pos() == Catch::Approx(0.0));
    REQUIRE(player.duration() == Catch::Approx(0.0));

    auto init_res = player.initialize();
    REQUIRE(init_res.has_value());
    REQUIRE(player.handle() != nullptr);

    // Initial state after init should remain Idle
    REQUIRE(player.state() == mpvx::PlaybackState::Idle);

    // Multiple initialize calls should be idempotent
    auto second_init = player.initialize();
    REQUIRE(second_init.has_value());

    player.shutdown();
    REQUIRE(player.handle() == nullptr);
}

TEST_CASE("Player Volume and Mute Controls", "[player]") {
    mpvx::Player player;
    auto init_res = player.initialize();
    REQUIRE(init_res.has_value());

    auto vol_res = player.set_volume(75.0);
    REQUIRE(vol_res.has_value());

    auto mute_res = player.set_mute(true);
    REQUIRE(mute_res.has_value());

    player.shutdown();
}

TEST_CASE("Player A/B Loop state machine", "[player][ab-loop]") {
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());

    REQUIRE(player.ab_loop_state() == mpvx::AbLoopState::Off);
    REQUIRE(!player.ab_loop_a().has_value());
    REQUIRE(!player.ab_loop_b().has_value());

    // Step 1: Off -> SetA
    REQUIRE(player.cycle_ab_loop().has_value());
    REQUIRE(player.ab_loop_state() == mpvx::AbLoopState::SetA);
    REQUIRE(player.ab_loop_a().has_value());
    REQUIRE(!player.ab_loop_b().has_value());

    // Step 2: SetA -> Active
    REQUIRE(player.cycle_ab_loop().has_value());
    REQUIRE(player.ab_loop_state() == mpvx::AbLoopState::Active);
    REQUIRE(player.ab_loop_a().has_value());
    REQUIRE(player.ab_loop_b().has_value());
    REQUIRE(*player.ab_loop_b() > *player.ab_loop_a());

    // Step 3: Active -> Off
    REQUIRE(player.cycle_ab_loop().has_value());
    REQUIRE(player.ab_loop_state() == mpvx::AbLoopState::Off);
    REQUIRE(!player.ab_loop_a().has_value());
    REQUIRE(!player.ab_loop_b().has_value());

    // Right-click clear from SetA
    REQUIRE(player.cycle_ab_loop().has_value());
    REQUIRE(player.ab_loop_state() == mpvx::AbLoopState::SetA);
    REQUIRE(player.clear_ab_loop().has_value());
    REQUIRE(player.ab_loop_state() == mpvx::AbLoopState::Off);
    REQUIRE(!player.ab_loop_a().has_value());
    REQUIRE(!player.ab_loop_b().has_value());

    // clear_ab_loop() sets the properties asynchronously; give mpv a moment to apply them.
    std::string ab_a = "unset";
    for (int waited = 0; waited <= 2000; waited += 10) {
        char* ab_a_str = mpv_get_property_string(player.handle(), "ab-loop-a");
        REQUIRE(ab_a_str != nullptr);
        ab_a = ab_a_str;
        mpv_free(ab_a_str);
        if (ab_a == "no") break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(ab_a == "no");

    player.shutdown();
}

TEST_CASE("Player LoopMode transitions", "[player][loop]") {
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    REQUIRE(player.loop_mode() == mpvx::LoopMode::Off);

    // Off -> File
    REQUIRE(player.set_loop_mode(mpvx::LoopMode::File).has_value());
    REQUIRE(player.loop_mode() == mpvx::LoopMode::File);
    REQUIRE(wait_mpv_prop_equals(player.handle(), "loop-file", "inf"));

    // File -> Playlist. With fewer than two mpv entries mpvx wraps its own queue, so mpv's
    // loop-playlist stays off (docs/playlists-queue-spec.md §3.5, R1).
    REQUIRE(player.set_loop_mode(mpvx::LoopMode::Playlist).has_value());
    REQUIRE(player.loop_mode() == mpvx::LoopMode::Playlist);
    REQUIRE(wait_mpv_prop_equals(player.handle(), "loop-file", "no"));
    REQUIRE(wait_mpv_prop_equals(player.handle(), "loop-playlist", "no"));

    // Playlist -> Off
    REQUIRE(player.set_loop_mode(mpvx::LoopMode::Off).has_value());
    REQUIRE(player.loop_mode() == mpvx::LoopMode::Off);
    REQUIRE(wait_mpv_prop_equals(player.handle(), "loop-file", "no"));
    REQUIRE(wait_mpv_prop_equals(player.handle(), "loop-playlist", "no"));

    player.shutdown();
}

TEST_CASE("Player Speed, Track, and Aspect controls", "[player][settings]") {
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());

    REQUIRE(player.set_speed(1.5).has_value());
    REQUIRE(std::abs(player.speed() - 1.5) < 0.001);

    REQUIRE(player.set_subtitle_track(-1).has_value());
    REQUIRE(wait_mpv_prop_equals(player.handle(), "sid", "no"));

    REQUIRE(player.set_audio_track(1).has_value());
    REQUIRE(player.set_hwdec("auto-safe").has_value());
    REQUIRE(player.set_aspect_override("16:9").has_value());
    REQUIRE(player.set_aspect_override("auto").has_value());

    REQUIRE(player.current_chapter() == -1);
    REQUIRE(player.set_chapter(2).has_value());
    REQUIRE(player.current_chapter() == 2);

    player.shutdown();
}

TEST_CASE("Player absolute seek forward and backward", "[player][seek]") {
    // Generate a 10-second seekable PCM WAV file in the temp dir (8000 Hz, mono, 8-bit unsigned PCM)
    const std::string wav_path = (std::filesystem::temp_directory_path() / "mpvx_test_seek_10s.wav").string();
    {
        constexpr uint32_t sample_rate = 8000;
        constexpr uint32_t num_samples = sample_rate * 10; // 10.0 seconds
        constexpr uint32_t data_size = num_samples;
        constexpr uint32_t riff_size = 36 + data_size;
        constexpr uint32_t fmt_size = 16;
        constexpr uint16_t audio_format = 1; // PCM
        constexpr uint16_t num_channels = 1;
        constexpr uint32_t byte_rate = sample_rate;
        constexpr uint16_t block_align = 1;
        constexpr uint16_t bits_per_sample = 8;

        std::ofstream out(wav_path, std::ios::binary | std::ios::trunc);
        out.write("RIFF", 4);
        out.write(reinterpret_cast<const char*>(&riff_size), 4);
        out.write("WAVEfmt ", 8);
        out.write(reinterpret_cast<const char*>(&fmt_size), 4);
        out.write(reinterpret_cast<const char*>(&audio_format), 2);
        out.write(reinterpret_cast<const char*>(&num_channels), 2);
        out.write(reinterpret_cast<const char*>(&sample_rate), 4);
        out.write(reinterpret_cast<const char*>(&byte_rate), 4);
        out.write(reinterpret_cast<const char*>(&block_align), 2);
        out.write(reinterpret_cast<const char*>(&bits_per_sample), 2);
        out.write("data", 4);
        out.write(reinterpret_cast<const char*>(&data_size), 4);
        std::vector<char> silence(data_size, static_cast<char>(0x80));
        out.write(silence.data(), static_cast<std::streamsize>(silence.size()));
    }

    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");

    std::atomic<int> seek_buffering_events{0};
    mpvx::PlayerCallbacks cbs;
    cbs.on_buffering_changed = [&](bool buffering) {
        if (buffering) {
            seek_buffering_events.fetch_add(1, std::memory_order_relaxed);
        }
    };
    player.set_callbacks(std::move(cbs));

    REQUIRE(player.load_file(wav_path).has_value());

    // Wait for file to load and duration to become available
    for (int i = 0; i < 40 && (player.duration() <= 0.0 || player.is_buffering()); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    REQUIRE(player.duration() >= 9.5);
    REQUIRE(player.pause().has_value());

    int before_seek = seek_buffering_events.load();

    // 1. Seek forward to 6.0s (absolute+exact) -> must enter buffering during seek and clear on PLAYBACK_RESTART
    REQUIRE(player.seek(6.0, true).has_value());
    REQUIRE(seek_buffering_events.load() > before_seek);
    for (int i = 0; i < 40 && (std::abs(player.time_pos() - 6.0) > 0.5 || player.is_buffering()); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    REQUIRE(player.time_pos() >= 5.5);
    REQUIRE(player.time_pos() <= 6.8);
    REQUIRE(player.is_buffering() == false);

    // 2. Seek backward to 1.5s (must move backwards to ~1.5s, NOT advance by +1.5s to 7.5s)
    REQUIRE(player.seek(1.5, true).has_value());
    for (int i = 0; i < 40 && std::abs(player.time_pos() - 1.5) > 0.5; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    REQUIRE(player.time_pos() >= 1.0);
    REQUIRE(player.time_pos() <= 2.2);

    player.shutdown();
}

TEST_CASE("Player Callbacks Registration and Re-entrant Query Safety", "[player][callbacks]") {
    mpvx::Player player;
    auto init_res = player.initialize();
    REQUIRE(init_res.has_value());

    int ab_callback_count = 0;
    int buffering_true_count = 0;
    int buffering_false_count = 0;
    mpvx::PlayerCallbacks cbs;
    cbs.on_buffering_changed = [&](bool buffering) {
        (void)player.is_buffering();
        if (buffering) {
            ++buffering_true_count;
        } else {
            ++buffering_false_count;
        }
    };
    cbs.on_ab_loop_changed = [&](mpvx::AbLoopState, std::optional<double>, std::optional<double>) {
        // Must not deadlock when querying Player getters inside callbacks
        (void)player.ab_loop_a();
        (void)player.ab_loop_b();
        (void)player.ab_loop_state();
        (void)player.duration();
        ++ab_callback_count;
    };
    cbs.on_loop_mode_changed = [&](mpvx::LoopMode) {
        (void)player.loop_mode();
    };
    cbs.on_speed_changed = [&](double) {
        (void)player.speed();
    };

    player.set_callbacks(std::move(cbs));
    REQUIRE(player.handle() != nullptr);

    // Trigger load_file (which invokes clear_ab_loop -> on_ab_loop_changed and sets buffering=true) and stop
    REQUIRE(player.load_file("av://lavfi:testsrc=duration=1:size=320x240:rate=15").has_value());
    REQUIRE(buffering_true_count >= 1);
    REQUIRE(player.cycle_ab_loop().has_value());
    REQUIRE(player.clear_ab_loop().has_value());
    REQUIRE(player.stop().has_value());
    REQUIRE(buffering_false_count >= 1);
    REQUIRE(ab_callback_count >= 3);

    player.shutdown();
}

TEST_CASE("VideoRenderer renders frames from vo=libmpv without blocking", "[player][renderer]") {
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());

    mpvx::VideoRenderer renderer;
    REQUIRE(renderer.initialize(player.handle(), 320, 240).has_value());

    std::atomic<int> frames_rendered{0};
    renderer.set_frame_callback([&](const mpvx::VideoRenderer::FrameBuffer& buf) {
        if (buf.width() == 320 && buf.height() == 240) {
            frames_rendered.fetch_add(1, std::memory_order_relaxed);
        }
    });

    REQUIRE(player.load_file("av://lavfi:testsrc=duration=1:size=320x240:rate=15").has_value());

    for (int i = 0; i < 40 && frames_rendered.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    REQUIRE(frames_rendered.load() > 0);

    renderer.shutdown();
    player.shutdown();
}

TEST_CASE("Player play/pause state consistency across load, pause-while-loading, and stop", "[player][state]") {
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");

    std::atomic<mpvx::PlaybackState> last_cb_state{mpvx::PlaybackState::Idle};
    std::atomic<int> state_cb_count{0};
    mpvx::PlayerCallbacks cbs;
    cbs.on_state_changed = [&](mpvx::PlaybackState st) {
        last_cb_state.store(st, std::memory_order_release);
        state_cb_count.fetch_add(1, std::memory_order_relaxed);
    };
    player.set_callbacks(std::move(cbs));

    // 1. Wait for initial property observation events to settle; must stay Idle and never pulse to Playing
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    REQUIRE(player.state() == mpvx::PlaybackState::Idle);
    REQUIRE(last_cb_state.load() == mpvx::PlaybackState::Idle);

    // Calling pause() while Idle must NOT transition state() away from Idle
    REQUIRE(player.pause().has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE(player.state() == mpvx::PlaybackState::Idle);

    // 2. Loading a file after being paused must automatically unpause and transition to Playing
    REQUIRE(player.load_file("av://lavfi:testsrc=duration=2:size=160x120:rate=15").has_value());
    for (int i = 0; i < 40 && player.state() != mpvx::PlaybackState::Playing; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    REQUIRE(player.state() == mpvx::PlaybackState::Playing);
    REQUIRE(last_cb_state.load() == mpvx::PlaybackState::Playing);
    REQUIRE(wait_mpv_prop_equals(player.handle(), "pause", "no"));

    // 3. Pausing immediately during load_file must settle in Paused (never overwritten to Playing by FILE_LOADED)
    REQUIRE(player.load_file("av://lavfi:testsrc=duration=2:size=160x120:rate=15").has_value());
    REQUIRE(player.pause().has_value());
    for (int i = 0; i < 40 && (player.is_buffering() || player.state() != mpvx::PlaybackState::Paused); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    REQUIRE(player.state() == mpvx::PlaybackState::Paused);
    REQUIRE(last_cb_state.load() == mpvx::PlaybackState::Paused);
    REQUIRE(wait_mpv_prop_equals(player.handle(), "pause", "yes"));

    // 4. toggle_pause() from Paused transitions back to Playing
    REQUIRE(player.toggle_pause().has_value());
    for (int i = 0; i < 40 && player.state() != mpvx::PlaybackState::Playing; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(player.state() == mpvx::PlaybackState::Playing);

    // 5. stop() immediately transitions state() to Idle
    REQUIRE(player.stop().has_value());
    REQUIRE(player.state() == mpvx::PlaybackState::Idle);
    REQUIRE(last_cb_state.load() == mpvx::PlaybackState::Idle);

    player.shutdown();
}




TEST_CASE("A file still opening never reports the previous file's position", "[player][state]") {
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");

    REQUIRE(player.load_file("av://lavfi:testsrc=duration=4:size=160x120:rate=15").has_value());
    for (int i = 0; i < 80 && !(player.is_file_loaded() && player.duration() > 0.0 && player.time_pos() > 0.2); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    REQUIRE(player.is_file_loaded());
    REQUIRE(player.duration() > 0.0);
    REQUIRE(player.time_pos() > 0.0);
    REQUIRE_FALSE(player.is_opening());
    // Paused, so no late time-pos update from this file races the checks below.
    REQUIRE(player.pause().has_value());
    REQUIRE(wait_mpv_prop_equals(player.handle(), "pause", "yes"));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Progress is saved only for a loaded file (main.cpp), and the new file starts from zero:
    // otherwise going back to the library while it opens saves the old position under it.
    REQUIRE(player.load_file("av://lavfi:testsrc=duration=2:size=160x120:rate=15").has_value());
    REQUIRE_FALSE(player.is_file_loaded());
    REQUIRE(player.is_opening());
    REQUIRE(player.time_pos() == Catch::Approx(0.0));
    REQUIRE(player.duration() == Catch::Approx(0.0));
    // Loaded on FILE_LOADED; opening ends later, on PLAYBACK_RESTART.
    for (int i = 0; i < 80 && (!player.is_file_loaded() || player.is_opening()); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    REQUIRE(player.is_file_loaded());
    REQUIRE_FALSE(player.is_opening());
}

namespace {
// slowfail://: an open that takes a while and then fails, like a Drive open interrupted by the
// next click (docs/google-drive-spec.md §5.1).
int slowfail_open(void* /*user_data*/, char* /*uri*/, mpv_stream_cb_info* /*info*/) {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    return MPV_ERROR_LOADING_FAILED;
}
} // namespace

TEST_CASE("A file replaced while opening neither reports its failure nor ends the new file's opening", "[player][state]") {
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");
    REQUIRE(mpv_stream_cb_add_ro(player.handle(), "slowfail", nullptr, slowfail_open) >= 0);
    std::atomic<int> errors{0};
    mpvx::PlayerCallbacks cbs;
    cbs.on_error = [&](const std::string&) { ++errors; };
    player.set_callbacks(std::move(cbs));

    // Not replaced: the failure is reported, and the player is no longer opening.
    REQUIRE(player.load_file("slowfail://a").has_value());
    for (int i = 0; i < 200 && errors.load() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(errors.load() == 1);
    REQUIRE_FALSE(player.is_opening());

    // Replaced while still opening: the new file stays "opening" until it loads (the GUI would
    // otherwise go back to the library), and nothing is reported for the old file. mpv usually
    // ends an aborted open as STOP; the END_FILE(ERROR) that races the next loadfile is what the
    // player's superseded check suppresses, and it can't be forced deterministically here.
    REQUIRE(player.load_file("slowfail://b").has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    REQUIRE(player.load_file("av://lavfi:testsrc=duration=2:size=160x120:rate=15").has_value());
    bool dropped = false;
    for (int i = 0; i < 2000 && !player.is_file_loaded(); ++i) {
        if (!player.is_opening() && !player.is_file_loaded()) dropped = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(player.is_file_loaded());
    REQUIRE_FALSE(dropped);
    REQUIRE(errors.load() == 1);
    player.shutdown();
}

TEST_CASE("Player tells playlist advance from real idleness", "[player][state][mini]") {
    // The mini player closes only on real idleness (docs/mini-player-ui-spec.md §3.7, §8):
    // END_FILE between playlist entries reports Idle, but is_idle_active() stays false.
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");
    std::this_thread::sleep_for(std::chrono::milliseconds(40));

    std::mutex mu;
    std::vector<bool> idle_active_at_idle; // is_idle_active() at each Idle notification
    std::atomic<bool> finished{false};
    mpvx::PlayerCallbacks cbs;
    cbs.on_state_changed = [&](mpvx::PlaybackState st) {
        if (st != mpvx::PlaybackState::Idle) return;
        const bool idle_active = player.is_idle_active();
        {
            std::lock_guard lock(mu);
            idle_active_at_idle.push_back(idle_active);
        }
        if (idle_active) finished.store(true);
    };
    player.set_callbacks(std::move(cbs));

    REQUIRE(player.load_file("av://lavfi:testsrc=duration=1:size=160x120:rate=15").has_value());
    for (int i = 0; i < 40 && player.state() == mpvx::PlaybackState::Idle; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(player.state() != mpvx::PlaybackState::Idle); // entry 1 loaded; now append entry 2
    const char* append[] = {"loadfile", "av://lavfi:testsrc=duration=0.3:size=160x120:rate=15", "append", nullptr};
    REQUIRE(mpv_command(player.handle(), append) >= 0);
    REQUIRE(wait_mpv_prop_equals(player.handle(), "playlist-count", "2"));

    // Entry 1 ends and mpv advances to entry 2 (keep-open=yes only holds the last entry).
    auto idle_count = [&] {
        std::lock_guard lock(mu);
        return idle_active_at_idle.size();
    };
    for (int i = 0; i < 200 && (idle_count() == 0 || player.state() == mpvx::PlaybackState::Idle); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(idle_count() >= 1);
    REQUIRE(player.state() != mpvx::PlaybackState::Idle); // entry 2 loaded
    REQUIRE_FALSE(finished.load());

    // Ending the session is real idleness.
    REQUIRE(player.stop().has_value());
    for (int i = 0; i < 100 && !finished.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(finished.load());

    std::lock_guard lock(mu);
    REQUIRE(idle_active_at_idle.size() >= 2);
    REQUIRE_FALSE(idle_active_at_idle.front()); // advancing to entry 2 is not idleness
    REQUIRE(idle_active_at_idle.back());        // the playlist ran out
    player.shutdown();
}

// ------------------------------------------------------------------ end of file (§3.3, §3.5)

namespace {

// A short silent PCM WAV (seekable, unlike lavfi sources), written to the system temp dir.
std::string write_silent_wav(const std::string& name, double seconds) {
    const std::string path = (std::filesystem::temp_directory_path() / name).string();
    constexpr uint32_t sample_rate = 8000;
    const auto num_samples = static_cast<uint32_t>(sample_rate * seconds);
    const uint32_t data_size = num_samples;
    const uint32_t riff_size = 36 + data_size;
    constexpr uint32_t fmt_size = 16;
    constexpr uint16_t audio_format = 1;
    constexpr uint16_t num_channels = 1;
    constexpr uint32_t byte_rate = sample_rate;
    constexpr uint16_t block_align = 1;
    constexpr uint16_t bits_per_sample = 8;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write("RIFF", 4);
    out.write(reinterpret_cast<const char*>(&riff_size), 4);
    out.write("WAVEfmt ", 8);
    out.write(reinterpret_cast<const char*>(&fmt_size), 4);
    out.write(reinterpret_cast<const char*>(&audio_format), 2);
    out.write(reinterpret_cast<const char*>(&num_channels), 2);
    out.write(reinterpret_cast<const char*>(&sample_rate), 4);
    out.write(reinterpret_cast<const char*>(&byte_rate), 4);
    out.write(reinterpret_cast<const char*>(&block_align), 2);
    out.write(reinterpret_cast<const char*>(&bits_per_sample), 2);
    out.write("data", 4);
    out.write(reinterpret_cast<const char*>(&data_size), 4);
    std::vector<char> silence(data_size, static_cast<char>(0x80));
    out.write(silence.data(), static_cast<std::streamsize>(silence.size()));
    return path;
}

template <typename Pred>
bool wait_for(Pred pred, int budget_ms = 4000) {
    for (int waited = 0; waited < budget_ms; waited += 10) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

struct EofProbe {
    std::atomic<int> count{0};
    std::atomic<bool> on_test_thread{false};
    std::thread::id test_thread = std::this_thread::get_id();
    mpvx::PlayerCallbacks callbacks() {
        mpvx::PlayerCallbacks cbs;
        cbs.on_eof_reached = [this] {
            if (std::this_thread::get_id() == test_thread) on_test_thread.store(true);
            count.fetch_add(1);
        };
        return cbs;
    }
};

} // namespace

TEST_CASE("End of file is reported once per end and re-armed by a replay", "[player][eof]") {
    const std::string wav = write_silent_wav("mpvx_test_eof_0_6s.wav", 0.6);
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");
    EofProbe probe;
    player.set_callbacks(probe.callbacks());

    REQUIRE(player.load_file(wav).has_value());
    REQUIRE(wait_for([&] { return probe.count.load() == 1; }));
    // keep-open=yes: still loaded, paused on the last frame, and reported only once.
    REQUIRE(player.is_file_loaded());
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    REQUIRE(probe.count.load() == 1);

    // play() at EOF restarts from 0:00 (Player::play), which re-arms detection.
    REQUIRE(player.is_paused());
    REQUIRE(player.play().has_value());
    REQUIRE(wait_for([&] { return probe.count.load() == 2; }));
    REQUIRE_FALSE(probe.on_test_thread.load());  // event thread; main.cpp marshals it (R6)
    player.shutdown();
}

TEST_CASE("Loop file never reports the end of the file", "[player][eof]") {
    const std::string wav = write_silent_wav("mpvx_test_eof_loopfile.wav", 0.3);
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");
    EofProbe probe;
    player.set_callbacks(probe.callbacks());
    REQUIRE(player.set_loop_mode(mpvx::LoopMode::File).has_value());
    REQUIRE(player.load_file(wav).has_value());
    REQUIRE(wait_for([&] { return player.is_file_loaded(); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));  // several loops
    REQUIRE(probe.count.load() == 0);
    player.shutdown();
}

TEST_CASE("R1: Loop playlist with one file still reaches the end of the file", "[player][eof][regression][R1]") {
    // mpvx owns the queue, so mpv's loop-playlist would reload the single file forever and
    // "Loop queue" would never advance (docs/playlists-queue-spec.md §3.5).
    const std::string wav = write_silent_wav("mpvx_test_eof_loopplaylist.wav", 0.4);
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");
    EofProbe probe;
    player.set_callbacks(probe.callbacks());
    REQUIRE(player.set_loop_mode(mpvx::LoopMode::Playlist).has_value());
    REQUIRE(player.load_file(wav).has_value());
    REQUIRE(wait_for([&] { return probe.count.load() == 1; }));
    REQUIRE(player.playlist_count() == 1);
    REQUIRE(player.loop_mode() == mpvx::LoopMode::Playlist);
    REQUIRE(wait_mpv_prop_equals(player.handle(), "loop-playlist", "no"));

    // A URL mpv expands itself (several mpv entries) still loops in mpv.
    const char* append[] = {"loadfile", wav.c_str(), "append", nullptr};
    REQUIRE(mpv_command(player.handle(), append) >= 0);
    REQUIRE(wait_for([&] { return player.playlist_count() == 2; }));
    REQUIRE(wait_mpv_prop_equals(player.handle(), "loop-playlist", "inf"));
    player.shutdown();
}

TEST_CASE("R6: A file replaced before its end reports no end; the new file's end is reported", "[player][eof][regression][R6]") {
    const std::string long_wav = write_silent_wav("mpvx_test_eof_long.wav", 3.0);
    const std::string short_wav = write_silent_wav("mpvx_test_eof_short.wav", 0.4);
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");
    REQUIRE(mpv_stream_cb_add_ro(player.handle(), "slowfail", nullptr, slowfail_open) >= 0);
    EofProbe probe;
    player.set_callbacks(probe.callbacks());

    REQUIRE(player.load_file(long_wav).has_value());
    REQUIRE(wait_for([&] { return player.is_file_loaded(); }));
    // Replaced by an open that fails: the long file never reached its end.
    REQUIRE(player.load_file("slowfail://x").has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    REQUIRE(probe.count.load() == 0);

    REQUIRE(player.load_file(short_wav).has_value());
    REQUIRE(wait_for([&] { return probe.count.load() == 1; }));
    player.shutdown();
}

TEST_CASE("Resume via set_pending_resume starts at target and guards can_record_progress", "[player][resume]") {
    const std::string wav = write_silent_wav("mpvx_test_resume_5s.wav", 5.0);
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");

    std::atomic<bool> saw_zero_recordable{false};
    std::atomic<double> first_recordable_pos{-1.0};
    mpvx::PlayerCallbacks cbs;
    cbs.on_time_pos = [&](double pos) {
        if (player.can_record_progress()) {
            double expected = -1.0;
            first_recordable_pos.compare_exchange_strong(expected, pos);
            if (pos < 2.0) {
                saw_zero_recordable.store(true);
            }
        }
    };
    player.set_callbacks(std::move(cbs));

    player.set_pending_resume(2.5);
    REQUIRE(player.load_file(wav).has_value());
    REQUIRE(player.current_path() == wav);
    REQUIRE_FALSE(player.can_record_progress());

    REQUIRE(wait_for([&] { return player.can_record_progress() && first_recordable_pos.load() >= 0.0; }, 5000));
    REQUIRE_FALSE(saw_zero_recordable.load());
    REQUIRE(first_recordable_pos.load() >= 2.0);
    REQUIRE(player.time_pos() >= 2.0);

    REQUIRE(player.stop().has_value());
    REQUIRE(player.current_path().empty());
    REQUIRE_FALSE(player.can_record_progress());
    player.shutdown();
}

TEST_CASE("Fallback set_pending_resume after load_file seeks to target", "[player][resume]") {
    const std::string wav = write_silent_wav("mpvx_test_resume_fallback_5s.wav", 5.0);
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");

    REQUIRE(player.load_file(wav).has_value());
    player.set_pending_resume(2.5);
    REQUIRE(wait_for([&] { return player.can_record_progress() && player.time_pos() >= 2.0; }, 5000));
    player.shutdown();
}

TEST_CASE("Atomic progress_snapshot stress under rapid load_file switching never crosses file A/B",
          "[player][snapshot]") {
    const std::string wav_a = write_silent_wav("mpvx_test_snap_a_2s.wav", 2.0);
    const std::string wav_b = write_silent_wav("mpvx_test_snap_b_6s.wav", 6.0);
    const std::string key_a = mpvx::history_key_for(wav_a);
    const std::string key_b = mpvx::history_key_for(wav_b);

    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");

    std::atomic<bool> stop{false};
    std::atomic<int> mismatches{0};
    auto check_snap = [&](const mpvx::PlaybackProgressSnapshot& s) {
        if (!s.can_record || s.duration_sec <= 0.0) return;
        if (s.canonical_key == key_a && s.duration_sec > 3.5) {
            mismatches.fetch_add(1, std::memory_order_relaxed);
        } else if (s.canonical_key == key_b && s.duration_sec < 3.5) {
            mismatches.fetch_add(1, std::memory_order_relaxed);
        }
    };

    mpvx::PlayerCallbacks cbs;
    cbs.on_time_pos = [&](double) { check_snap(player.progress_snapshot()); };
    player.set_callbacks(std::move(cbs));

    std::thread reader([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            check_snap(player.progress_snapshot());
        }
    });

    for (int i = 0; i < 12; ++i) {
        REQUIRE(player.load_file((i % 2 == 0) ? wav_a : wav_b).has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
    REQUIRE(wait_for([&] {
        const auto s = player.progress_snapshot();
        return s.can_record && s.canonical_key == key_b && s.duration_sec > 5.0;
    }, 5000));

    stop.store(true, std::memory_order_relaxed);
    reader.join();
    REQUIRE(mismatches.load() == 0);
    player.shutdown();
}

TEST_CASE("Two quick load_file() calls: the second file keeps its path and progress", "[player][snapshot][regression]") {
    // mpv's start of the first file was credited to the second request, and its end then cleared
    // the second file's path: it played without one, so nothing was saved in the watch history.
    const std::string wav_a = write_silent_wav("mpvx_test_quick_a.wav", 2.0);
    const std::string wav_b = write_silent_wav("mpvx_test_quick_b.wav", 6.0);
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");
    // Holds the event thread, as a busy computer does, so that both requests are made before it
    // hears of the first file.
    std::mutex hold;
    mpvx::PlayerCallbacks cbs;
    cbs.on_volume = [&](double) { std::lock_guard wait(hold); };
    player.set_callbacks(std::move(cbs));
    for (int i = 0; i < 3; ++i) {
        INFO("round " << i);
        {
            std::lock_guard held(hold);
            REQUIRE(player.set_volume(50.0 + i).has_value());
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            REQUIRE(player.load_file(wav_a).has_value());
            std::this_thread::sleep_for(std::chrono::milliseconds(100));  // mpv opens it
            REQUIRE(player.load_file(wav_b).has_value());
        }
        REQUIRE(wait_for([&] { return player.is_file_loaded() && !player.is_opening() && player.duration() > 5.0; }));
        REQUIRE(player.current_path() == wav_b);
        REQUIRE(wait_for([&] { return player.progress_snapshot().can_record; }));
    }
    player.shutdown();
}

TEST_CASE("Resumed video clears start= so LoopMode::File wraps to 0:00 and superseded loads preserve resume",
          "[player][resume][loop][B2][B8]") {
    const std::string wav_a = write_silent_wav("mpvx_test_loop_a.wav", 3.0);
    const std::string wav_b = write_silent_wav("mpvx_test_loop_b.wav", 3.0);

    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");
    REQUIRE(player.set_loop_mode(mpvx::LoopMode::File).has_value());

    // Superseded load: load wav_a then immediately replace with resumed wav_b (B2)
    REQUIRE(player.load_file(wav_a).has_value());
    player.set_pending_resume(2.2);
    REQUIRE(player.load_file(wav_b).has_value());

    REQUIRE(wait_for([&] {
        const auto s = player.progress_snapshot();
        return s.can_record && s.canonical_key == mpvx::history_key_for(wav_b) && s.position_sec >= 1.8;
    }, 5000));

    // start= must be cleared to "none" after resume settles (B8)
    REQUIRE(wait_mpv_prop_equals(player.handle(), "start", "none"));

    // After looping past the 3.0s end, playback must wrap near 0:00 (not 2.2s)
    REQUIRE(wait_for([&] {
        const auto s = player.progress_snapshot();
        return s.can_record && s.position_sec < 1.2;
    }, 5000));

    player.shutdown();
}

TEST_CASE("Multi-item mpv playlist attributes progress_snapshot to active item path",
          "[player][playlist][B10]") {
    const std::string wav_a = write_silent_wav("mpvx_test_pl_item1.wav", 2.0);
    const std::string wav_b = write_silent_wav("mpvx_test_pl_item2.wav", 4.0);
    const std::string key_b = mpvx::history_key_for(wav_b);

    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");

    REQUIRE(player.load_file(wav_a).has_value());
    REQUIRE(wait_for([&] { return player.is_file_loaded(); }, 5000));

    const char* append[] = {"loadfile", wav_b.c_str(), "append", nullptr};
    REQUIRE(mpv_command(player.handle(), append) >= 0);
    REQUIRE(wait_for([&] { return player.playlist_count() == 2; }, 5000));

    REQUIRE(player.playlist_next().has_value());
    REQUIRE(wait_for([&] {
        const auto s = player.progress_snapshot();
        return s.can_record && s.canonical_key == key_b && s.duration_sec > 3.0;
    }, 5000));

    player.shutdown();
}

// ------------------------------------------------------------------ play/pause requests

TEST_CASE("Rapid play/pause: the newest request wins at once and stays", "[player][state]") {
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");
    std::atomic<int> errors{0};
    mpvx::PlayerCallbacks cbs;
    cbs.on_error = [&](const std::string&) { errors.fetch_add(1); };
    player.set_callbacks(std::move(cbs));

    REQUIRE(player.load_file("av://lavfi:testsrc=duration=60:size=160x120:rate=15").has_value());
    REQUIRE(wait_for([&] { return player.state() == mpvx::PlaybackState::Playing; }));

    // Taps faster than mpv answers. Right after each one, and for as long as it stands, the
    // player reports what was asked for last: a report of an older request never shows up.
    int undone = 0;
    bool want_paused = false;
    for (int i = 0; i < 300; ++i) {
        want_paused = (i % 2) == 0;
        REQUIRE((want_paused ? player.pause() : player.play()).has_value());
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(200 * (i % 7));
        do {
            if (player.is_paused() != want_paused || player.wants_playing() == want_paused) ++undone;
        } while (std::chrono::steady_clock::now() < until);
    }
    CHECK(undone == 0);

    // Once mpv has applied them all, state() and mpv agree with the last request.
    REQUIRE(want_paused == false);
    REQUIRE(wait_mpv_prop_equals(player.handle(), "pause", "no"));
    REQUIRE(wait_for([&] { return player.state() == mpvx::PlaybackState::Playing; }));
    CHECK_FALSE(player.is_paused());
    REQUIRE(player.pause().has_value());
    REQUIRE(wait_for([&] { return player.state() == mpvx::PlaybackState::Paused; }));
    CHECK(player.is_paused());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(player.state() == mpvx::PlaybackState::Paused);
    CHECK(errors.load() == 0);
    player.shutdown();
}

TEST_CASE("wants_playing: what the play/pause button shows, also while a file opens", "[player][state]") {
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_set_property_string(player.handle(), "vo", "null");
    mpv_set_property_string(player.handle(), "ao", "null");

    CHECK_FALSE(player.wants_playing());  // nothing loaded
    REQUIRE(player.load_file("av://lavfi:testsrc=duration=60:size=160x120:rate=15").has_value());
    // Opening: state() is still Idle, but the button already shows Pause.
    CHECK(player.is_opening());
    CHECK(player.wants_playing());
    REQUIRE(player.pause().has_value());
    CHECK_FALSE(player.wants_playing());
    REQUIRE(wait_for([&] { return player.is_file_loaded() && player.state() == mpvx::PlaybackState::Paused; }));
    CHECK_FALSE(player.wants_playing());
    REQUIRE(player.play().has_value());
    CHECK(player.wants_playing());
    REQUIRE(wait_for([&] { return player.state() == mpvx::PlaybackState::Playing; }));
    REQUIRE(player.stop().has_value());
    CHECK_FALSE(player.wants_playing());
    // Pausing with nothing loaded leaves nothing to play, and the next file starts playing.
    REQUIRE(player.pause().has_value());
    CHECK_FALSE(player.wants_playing());
    REQUIRE(player.load_file("av://lavfi:testsrc=duration=60:size=160x120:rate=15").has_value());
    CHECK(player.wants_playing());
    REQUIRE(wait_for([&] { return player.state() == mpvx::PlaybackState::Playing; }));
    player.shutdown();
}

// Android frees the render context with the surface (app hidden, screen locked) and switches the
// video track off first, then back on with a new context (docs/android-port-spec.md §5.3.4).
// A file without audio must survive that, paused or playing, where it was.
TEST_CASE("A video without audio stays open while its video track is off", "[player][state]") {
    mpvx::Player player;
    REQUIRE(player.initialize().has_value());
    mpv_handle* mpv = player.handle();
    mpv_set_property_string(mpv, "vo", "null");
    mpv_set_property_string(mpv, "ao", "null");
    std::atomic<int> errors{0};
    mpvx::PlayerCallbacks cbs;
    cbs.on_error = [&](const std::string&) { errors.fetch_add(1); };
    player.set_callbacks(std::move(cbs));

    REQUIRE(player.load_file("av://lavfi:testsrc=duration=60:size=160x120:rate=15").has_value());
    REQUIRE(wait_for([&] { return player.state() == mpvx::PlaybackState::Playing && player.time_pos() > 0.3; }));
    REQUIRE(wait_mpv_prop_equals(mpv, "vid", "1"));

    // Paused: stays loaded and paused, and comes back at the same position.
    REQUIRE(player.pause().has_value());
    REQUIRE(wait_for([&] { return player.state() == mpvx::PlaybackState::Paused; }));
    const double paused_at = player.time_pos();
    REQUIRE(mpv_set_property_string(mpv, "vid", "no") >= 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK(player.is_file_loaded());
    CHECK(player.state() == mpvx::PlaybackState::Paused);
    CHECK(errors.load() == 0);
    REQUIRE(mpv_set_property_string(mpv, "vid", "auto") >= 0);
    REQUIRE(wait_mpv_prop_equals(mpv, "vid", "1"));
    CHECK(player.time_pos() == Catch::Approx(paused_at).margin(0.1));

    // Playing: stays loaded with the track off, and plays on with it back.
    REQUIRE(player.play().has_value());
    REQUIRE(wait_for([&] { return player.state() == mpvx::PlaybackState::Playing; }));
    REQUIRE(mpv_set_property_string(mpv, "vid", "no") >= 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK(player.is_file_loaded());
    CHECK(errors.load() == 0);
    REQUIRE(mpv_set_property_string(mpv, "vid", "auto") >= 0);
    REQUIRE(wait_mpv_prop_equals(mpv, "vid", "1"));
    const double resumed_at = player.time_pos();
    CHECK(wait_for([&] { return player.time_pos() > resumed_at + 0.3; }));
    CHECK(player.state() == mpvx::PlaybackState::Playing);
    CHECK(errors.load() == 0);
    player.shutdown();
}
