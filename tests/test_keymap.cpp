#include "support/slint_testing.hpp"
#include "app-window.h"
#include "app/key_controller.hpp"
#include "mpvx/config.hpp"
#include "mpvx/keymap.hpp"

#include <private/slint_testing_internal.h>

#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

// Counting allocator for "Zero allocations in resolve" (spec §9.5, §11.2). Counts only while
// g_count_allocs is set.
namespace {
std::atomic<bool> g_count_allocs{false};
std::atomic<std::size_t> g_allocs{0};
} // namespace

// Not under AddressSanitizer: ASan owns operator new/delete, and a malloc/free replacement here
// makes every allocation that crosses a shared library look like an alloc-dealloc mismatch.
#if !defined(__SANITIZE_ADDRESS__)
#define MPVX_COUNTING_ALLOCATOR 1
// noinline: when GCC inlines only one of a pair, it warns about a mismatched new/delete.
[[gnu::noinline]] void* operator new(std::size_t n) {
    if (g_count_allocs.load(std::memory_order_relaxed)) g_allocs.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
[[gnu::noinline]] void* operator new[](std::size_t n) { return ::operator new(n); }
[[gnu::noinline]] void operator delete(void* p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void* p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::size_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
#endif

namespace {

using mpvx::Action;
using mpvx::Ctx;
using mpvx::KeyChord;
using mpvx::Mods;

constexpr mpvx::ContextMask kPlayer = mpvx::active_contexts(true, false, false);
constexpr mpvx::ContextMask kPicker = mpvx::active_contexts(false, false, false);
constexpr mpvx::ContextMask kPickerMini = mpvx::active_contexts(false, true, false);
constexpr mpvx::ContextMask kSettings = mpvx::active_contexts(false, false, true);

KeyChord chord(std::string_view s) {
    const auto c = mpvx::parse_chord(s);
    REQUIRE(c.has_value());
    return *c;
}

std::string utf8(char32_t cp) {
    std::string out;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return out;
}

std::string_view sv(std::u8string_view k) { return {reinterpret_cast<const char*>(k.data()), k.size()}; }

} // namespace

TEST_CASE("Defaults match mpv keybinds", "[keymap]") {
    mpvx::KeyDispatcher d;
    d.rebuild(mpvx::Keymap::defaults());
    auto in = [&](std::string_view c, mpvx::ContextMask m) { return d.resolve(chord(c), m, false); };

    // Player view (mpv default input.conf)
    CHECK(in("Space", kPlayer) == Action::PlayPause);
    CHECK(in("P", kPlayer) == Action::PlayPause);
    CHECK(in("<", kPlayer) == Action::Previous);
    CHECK(in(">", kPlayer) == Action::Next);
    CHECK(in("Enter", kPlayer) == Action::Next);
    CHECK(in("]", kPlayer) == Action::SpeedUp);
    CHECK(in("[", kPlayer) == Action::SpeedDown);
    CHECK(in("Backspace", kPlayer) == Action::ResetSpeed);
    CHECK(in("F8", kPlayer) == Action::ShowQueue);
    CHECK(in("Left", kPlayer) == Action::SeekBackward);
    CHECK(in("Right", kPlayer) == Action::SeekForward);
    CHECK(in("0", kPlayer) == Action::VolumeUp);
    CHECK(in("*", kPlayer) == Action::VolumeUp);
    CHECK(in("9", kPlayer) == Action::VolumeDown);
    CHECK(in("/", kPlayer) == Action::VolumeDown);
    CHECK(in("M", kPlayer) == Action::ToggleMute);
    CHECK(in("J", kPlayer) == Action::CycleSubtitles);
    CHECK(in("#", kPlayer) == Action::CycleAudioTrack);
    CHECK(in("F", kPlayer) == Action::ToggleFullscreen);
    CHECK(in("F11", kPlayer) == Action::ToggleFullscreen);
    CHECK(in("L", kPlayer) == Action::CycleAbLoop);
    CHECK(in("Shift+L", kPlayer) == Action::CycleLoopMode);
    CHECK(in("Esc", kPlayer) == Action::Back);
    CHECK(in("I", kPlayer) == Action::MediaInfo);
    CHECK(in("Q", kPlayer) == Action::Quit);
    CHECK(in("Shift+Q", kPlayer) == Action::Quit);
    CHECK(in("Ctrl+P", kPlayer) == Action::AddToPlaylist);
    CHECK(in("Ctrl+Shift+P", kPlayer) == Action::QuickAddToPlaylist);
    CHECK_FALSE(in("Ctrl+B", kPlayer));

    // Picker view
    CHECK(in("Ctrl+B", kPicker) == Action::ToggleSidebar);
    CHECK(in("/", kPicker) == Action::FocusSearch);
    CHECK(in("Ctrl+F", kPicker) == Action::FocusSearch);
    CHECK(in("Backspace", kPicker) == Action::NavigateUp);
    CHECK(in("Esc", kPicker) == Action::Back);
    CHECK_FALSE(in("Space", kPicker));  // no mini player: Space does nothing in the picker
    CHECK_FALSE(in("Ctrl+W", kPicker));
    CHECK_FALSE(in("P", kPicker));
    CHECK_FALSE(in("F", kPicker));
    CHECK_FALSE(in("I", kPicker));
    CHECK_FALSE(in("Q", kPicker));
    CHECK_FALSE(in("Shift+Q", kPicker));

    // Mini player in the picker
    CHECK(in("Space", kPickerMini) == Action::MiniPlayPause);
    CHECK(in("P", kPickerMini) == Action::MiniPlayPause);
    CHECK(in("F8", kPickerMini) == Action::MiniShowQueue);
    CHECK(in("Ctrl+W", kPickerMini) == Action::PauseAndMinimize);
    CHECK(in("Ctrl+B", kPickerMini) == Action::ToggleSidebar);

    // Global shortcuts
    CHECK(in("Ctrl+,", kPlayer) == Action::OpenSettings);
    CHECK(in("Ctrl+,", kPicker) == Action::OpenSettings);
    // While Settings is open, only Global actions resolve.
    CHECK(in("Ctrl+,", kSettings) == Action::OpenSettings);
    CHECK_FALSE(in("Space", kSettings));
    CHECK_FALSE(in("Ctrl+B", kSettings));
    CHECK_FALSE(in("I", kSettings));
    CHECK_FALSE(in("Q", kSettings));
    CHECK_FALSE(in("Shift+Q", kSettings));
    // Library keyboard focus (glass spec §11.1): arrows move focus in the Picker, seek in the Player.
    CHECK(in("Left", kPicker) == Action::FocusLeft);
    CHECK(in("Down", kPicker) == Action::FocusDown);
    CHECK(in("Enter", kPicker) == Action::ActivateFocused);
    CHECK(in("Home", kPicker) == Action::FocusUpNext);
    CHECK(in("Left", kPlayer) == Action::SeekBackward);
}

TEST_CASE("Action table is generated from the annotations", "[keymap][reflect]") {
    STATIC_REQUIRE(mpvx::kActionCount == 48);  // +7 library focus actions (glass spec §11.1)
    const auto& m = mpvx::action_meta(Action::LoadExternalSubtitle);
    REQUIRE(std::string_view(m.key) == "load_external_subtitle");
    REQUIRE(std::string_view(m.label) == "Load external subtitle");
    REQUIRE(m.group == mpvx::Group::Tracks);
    REQUIRE(std::string_view(m.group_label) == "Tracks");
    REQUIRE(m.defaults.empty());
    REQUIRE(mpvx::action_meta(Action::FocusSearch).defaults.size() == 2);
    REQUIRE(mpvx::action_from_key("toggle_sidebar") == Action::ToggleSidebar);
    REQUIRE_FALSE(mpvx::action_from_key("ToggleSidebar").has_value());
    STATIC_REQUIRE(mpvx::keymap_conflict_free(mpvx::Keymap::defaults()));
}

TEST_CASE("Chord parse/format round-trip", "[keymap]") {
    std::vector<std::string_view> named;
    {
        using namespace slint::platform::key_codes;
        for (std::u8string_view k : {Backspace, Tab, Return, Escape, Delete, Space, UpArrow, DownArrow, LeftArrow,
                                     RightArrow, F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12, F13, F14, F15, F16,
                                     F17, F18, F19, F20, F21, F22, F23, F24, Insert, Home, End, PageUp, PageDown}) {
            named.push_back(sv(k));
        }
    }
    for (std::string_view text : named) {
        for (int bits = 0; bits < 16; ++bits) {
            INFO(std::format("key U+{:04X} mods {}", static_cast<unsigned>(mpvx::detail::single_code_point(text)), bits));
            const auto c = mpvx::normalize_key(text, bits & 1, bits & 2, bits & 4, bits & 8);
            REQUIRE(c.has_value());
            const std::string s = mpvx::format_chord(*c);
            // Unwrapped first: libc++'s expected<T>==T constraint recurses under Catch's decomposer.
            const auto parsed = mpvx::parse_chord(s);
            REQUIRE(parsed.has_value());
            REQUIRE(*parsed == *c);
        }
    }
    for (char32_t ch = 0x21; ch < 0x7f; ++ch) {
        for (int bits = 0; bits < 16; ++bits) {
            const std::string text = utf8(ch);
            INFO(std::format("'{}' mods {}", text, bits));
            const auto c = mpvx::normalize_key(text, bits & 1, bits & 2, bits & 4, bits & 8);
            REQUIRE(c.has_value());
            const std::string s = mpvx::format_chord(*c);
            // Unwrapped first: libc++'s expected<T>==T constraint recurses under Catch's decomposer.
            const auto parsed = mpvx::parse_chord(s);
            REQUIRE(parsed.has_value());
            REQUIRE(*parsed == *c);
        }
    }
    REQUIRE(mpvx::format_chord(chord("shift+ctrl+n")) == "Ctrl+Shift+N");
    REQUIRE(mpvx::format_chord(chord("Ctrl++")) == "Ctrl++");
    REQUIRE(mpvx::format_chord(chord("←")) == "Left");
    REQUIRE(mpvx::format_chord(chord("Escape")) == "Esc");
    REQUIRE(mpvx::chord_a11y(chord("Ctrl+B")) == "Control plus B");
    const auto caps = mpvx::format_chord_caps(chord("Ctrl+Left"));
    REQUIRE(caps.size() == 2);
    REQUIRE(caps[1].label == "←");
    REQUIRE(caps[1].a11y == "Left arrow");
    REQUIRE(mpvx::format_chord_caps(chord("Space"))[0].wide);

    REQUIRE(mpvx::parse_chord("Crtl+B").error() == mpvx::ChordError::UnknownModifier);
    REQUIRE(mpvx::parse_chord("Ctrl+").error() == mpvx::ChordError::MissingKey);
    REQUIRE(mpvx::parse_chord("Ctrl+Ctrl+B").error() == mpvx::ChordError::DuplicateModifier);
    REQUIRE(mpvx::parse_chord("Shift+/").error() == mpvx::ChordError::ShiftWithCharacter);
    REQUIRE(mpvx::parse_chord("Hyper").error() == mpvx::ChordError::UnknownKey);
    REQUIRE(mpvx::parse_chord("Ctrl").error() == mpvx::ChordError::ModifierOnly);
    REQUIRE(mpvx::parse_chord("F25").error() == mpvx::ChordError::UnknownKey);
    REQUIRE(mpvx::parse_chord("").error() == mpvx::ChordError::Empty);
}

TEST_CASE("Normalization", "[keymap]") {
    // CapsLock: "K" without Shift is plain k.
    REQUIRE(mpvx::normalize_key("K", false, false, false, false) == KeyChord{U'k', Mods::None});
    REQUIRE(mpvx::normalize_key("K", false, false, true, false) == KeyChord{U'k', Mods::Shift});
    // Shift is dropped for characters: the character already encodes it.
    REQUIRE(mpvx::normalize_key("?", false, false, true, false) == KeyChord{U'?', Mods::None});
    REQUIRE(mpvx::normalize_key("л", false, false, true, false) == KeyChord{U'л', Mods::None});
    // meta -> Super
    REQUIRE(mpvx::normalize_key("b", false, false, false, true) == KeyChord{U'b', Mods::Super});
    // Backtab is Shift+Tab; named keys keep Shift.
    REQUIRE(mpvx::normalize_key(sv(slint::platform::key_codes::Backtab), false, false, false, false) ==
            KeyChord{mpvx::keys::Tab, Mods::Shift});
    REQUIRE(mpvx::normalize_key(sv(slint::platform::key_codes::Escape), false, false, true, false) ==
            KeyChord{mpvx::keys::Escape, Mods::Shift});
    // Modifier-only events and empty text produce no chord.
    REQUIRE_FALSE(mpvx::normalize_key(sv(slint::platform::key_codes::Control), true, false, false, false));
    REQUIRE_FALSE(mpvx::normalize_key(sv(slint::platform::key_codes::Shift), false, false, true, false));
    REQUIRE_FALSE(mpvx::normalize_key("", false, false, false, false));
    REQUIRE_FALSE(mpvx::normalize_key("ab", false, false, false, false));
    // Ctrl+letter delivered as a control character.
    REQUIRE(mpvx::normalize_key("\x02", true, false, false, false) == KeyChord{U'b', Mods::Ctrl});
}

TEST_CASE("Context overlap matrix", "[keymap]") {
    REQUIRE_FALSE(mpvx::contexts_overlap(Ctx::Player, Ctx::Mini));
    REQUIRE_FALSE(mpvx::contexts_overlap(Ctx::Player, Ctx::Picker));
    REQUIRE(mpvx::contexts_overlap(Ctx::Picker, Ctx::Mini));
    for (Ctx c : {Ctx::Global, Ctx::Player, Ctx::Picker, Ctx::Mini, Ctx::Settings}) {
        REQUIRE(mpvx::contexts_overlap(Ctx::Global, c));
        REQUIRE(mpvx::contexts_overlap(c, c));
    }

    mpvx::Keymap k = mpvx::Keymap::defaults();
    // Space in Player and in Mini Player: allowed.
    REQUIRE_FALSE(k.conflict(chord("Space"), Ctx::Mini, Action::MiniPlayPause).has_value());
    // Ctrl+B in Picker vs Mini: conflicts.
    REQUIRE(k.conflict(chord("Ctrl+B"), Ctx::Mini, Action::PauseAndMinimize) == Action::ToggleSidebar);
    // Global conflicts with everything.
    REQUIRE(k.conflict(chord("Space"), Ctx::Global, Action::OpenFile) == Action::PlayPause);
    k[Action::PauseAndMinimize] = {chord("Ctrl+B")};
    REQUIRE_FALSE(mpvx::keymap_conflict_free(k));
}

TEST_CASE("Repeat policy", "[keymap]") {
    mpvx::KeyDispatcher d;
    d.rebuild(mpvx::Keymap::defaults());
    REQUIRE(d.resolve(chord("Left"), kPlayer, true) == Action::SeekBackward);
    REQUIRE(d.resolve(chord("0"), kPlayer, true) == Action::VolumeUp);
    REQUIRE(d.resolve(chord("9"), kPlayer, true) == Action::VolumeDown);
    REQUIRE(d.resolve(chord("]"), kPlayer, true) == Action::SpeedUp);
    REQUIRE_FALSE(d.resolve(chord("F"), kPlayer, true).has_value());
    REQUIRE(d.resolve(chord("F"), kPlayer, false) == Action::ToggleFullscreen);
}

TEST_CASE("Text-field rule", "[keymap][ui]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    int settings = 0;
    int focus = 0;
    auto keys = mpvx::app::KeyController::install(ui, mpvx::Keymap::defaults(),
                                                  {.default_speed = {}, .open_settings = [&] { ++settings; }, .back_in_settings = {},
                                                   .toggle_autoplay = {}, .dismiss_end_hud = {},
                                                   .add_to_playlist = {}, .toggle_queue = {}, .run_command = {}});
    ui->on_picker_navigate_up([&] { ++focus; });
    KeyContext ctx{AppViewMode::Picker, MiniState::Hidden, false, true, false};
    REQUIRE_FALSE(keys->handle({"/", false, false, false, false, false}, ctx));
    REQUIRE_FALSE(keys->handle({slint::SharedString(sv(slint::platform::key_codes::Backspace)), false, false, false, false, false}, ctx));
    REQUIRE(focus == 0);
    REQUIRE(keys->handle({",", true, false, false, false, false}, ctx));
    REQUIRE(settings == 1);
    ctx.text_focused = false;
    REQUIRE(keys->handle({slint::SharedString(sv(slint::platform::key_codes::Backspace)), false, false, false, false, false}, ctx));
    REQUIRE(focus == 1);
}

TEST_CASE("Player keys execute the same callbacks as before", "[keymap][ui]") {
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    auto keys = mpvx::app::KeyController::install(ui, mpvx::Keymap::defaults());
    ui->set_view_mode(AppViewMode::Player);
    ui->set_seek_step(10.0f);
    ui->set_volume(98.0f);
    std::vector<float> seeks;
    std::vector<float> volumes;
    int to_picker = 0;
    int fullscreen = 0;
    ui->on_relative_seek_requested([&](float d) { seeks.push_back(d); });
    ui->on_volume_changed([&](float v) { volumes.push_back(v); });
    ui->on_return_to_picker_clicked([&] { ++to_picker; });
    ui->on_fullscreen_toggled([&] { ++fullscreen; });
    auto press = [&](std::u8string_view k) {
        ui->window().dispatch_key_press_event(slint::SharedString(sv(k)));
        ui->window().dispatch_key_release_event(slint::SharedString(sv(k)));
    };
    using namespace slint::platform::key_codes;
    press(LeftArrow);
    press(RightArrow);
    REQUIRE(seeks == std::vector<float>{-10.0f, 10.0f});
    // Volume keys clamp at playback.volume_max (ui.volume-max), not a fixed 100.
    ui->set_volume_max(100.0f);
    press(u8"0");
    REQUIRE(volumes == std::vector<float>{100.0f});
    ui->set_volume_max(150.0f);
    ui->set_volume(148.0f);
    press(u8"0");
    REQUIRE(volumes == std::vector<float>{100.0f, 150.0f});
    // Rapid presses accumulate without waiting for mpv's async property callback.
    ui->set_volume(50.0f);
    ui->set_volume_step(5.0f);
    volumes.clear();
    press(u8"0");
    press(u8"0");
    press(u8"9");
    REQUIRE(volumes == std::vector<float>{55.0f, 60.0f, 55.0f});
    REQUIRE(ui->get_volume() == Catch::Approx(55.0f));

    // Rapid audio track cycling advances optimistically without waiting for mpv.
    auto tracks = std::make_shared<slint::VectorModel<TrackItem>>(std::vector<TrackItem>{
        {1, "English", "en", "", true},
        {2, "Japanese", "ja", "", false},
        {3, "French", "fr", "", false},
    });
    ui->set_audio_tracks(tracks);
    std::vector<int> selected_audio;
    ui->on_audio_track_selected([&](int id) { selected_audio.push_back(id); });
    press(u8"#");
    press(u8"#");
    REQUIRE(selected_audio == std::vector<int>{2, 3});

    // Switching from Picker (with search focused) to Player returns focus to key-scope.
    ui->set_view_mode(AppViewMode::Picker);
    slint::cbindgen_private::slint_mock_elapsed_time(20);
    ui->invoke_focus_search();
    ui->set_view_mode(AppViewMode::Player);
    slint::cbindgen_private::slint_mock_elapsed_time(20);
    int play_pause = 0;
    ui->on_play_pause_clicked([&] { ++play_pause; });
    press(u8" ");
    REQUIRE(play_pause == 1);

    ui->set_active_popover(ActivePopover::AppMenu);
    press(Escape);
    REQUIRE(ui->get_active_popover() == ActivePopover::None);
    REQUIRE(to_picker == 0);
    ui->set_is_fullscreen(true);
    press(Escape);
    REQUIRE(fullscreen == 1);
    ui->set_is_fullscreen(false);
    press(Escape);
    REQUIRE(to_picker == 1);
}

TEST_CASE("R9: On the End HUD, Space and Enter act on it and Esc dismisses it first", "[keymap][ui][regression][R9]") {
    // docs/playlists-queue-spec.md §4.3: Space must not toggle pause under the HUD, and Esc
    // dismisses it without leaving the player (a new Back layer before fullscreen / library).
    ensure_slint_testing_backend();
    auto ui = MainWindow::create();
    int dismissed = 0;
    int toggled_autoplay = 0;
    auto keys = mpvx::app::KeyController::install(
        ui, mpvx::Keymap::defaults(),
        {.default_speed = {},
         .open_settings = {},
         .back_in_settings = {},
         .toggle_autoplay = [&] { ++toggled_autoplay; },
         .dismiss_end_hud =
             [&] {
                 if (!ui->get_end_hud_visible()) return false;
                 ++dismissed;
                 ui->set_end_hud_active(false);
                 return true;
             },
         .add_to_playlist = {},
         .toggle_queue = {}, .run_command = {}});
    ui->set_view_mode(AppViewMode::Player);
    ui->set_end_hud_active(true);
    ui->set_end_hud_has_next(true);
    REQUIRE(ui->get_end_hud_visible());
    int play_pause = 0;
    int play_next = 0;
    int replay = 0;
    int to_picker = 0;
    ui->on_play_pause_clicked([&] { ++play_pause; });
    ui->on_end_hud_play_next([&] { ++play_next; });
    ui->on_end_hud_replay([&] { ++replay; });
    ui->on_return_to_picker_clicked([&] { ++to_picker; });
    auto press = [&](std::u8string_view k) {
        ui->window().dispatch_key_press_event(slint::SharedString(sv(k)));
        ui->window().dispatch_key_release_event(slint::SharedString(sv(k)));
    };
    using namespace slint::platform::key_codes;
    press(u8" ");
    press(Return);
    REQUIRE(play_next == 2);
    REQUIRE(play_pause == 0);
    ui->set_end_hud_has_next(false);  // end-of-queue form: the primary button is Replay
    press(u8" ");
    REQUIRE(replay == 1);
    REQUIRE(play_pause == 0);

    press(Escape);
    REQUIRE(dismissed == 1);
    REQUIRE(to_picker == 0);
    REQUIRE_FALSE(ui->get_end_hud_visible());
    press(u8" ");  // HUD gone: Space is Play / Pause again
    REQUIRE(play_pause == 1);
    press(Escape);
    REQUIRE(to_picker == 1);

    // The HUD shows only in the full player: never over the library or in the mini tile.
    ui->set_end_hud_active(true);
    ui->set_view_mode(AppViewMode::Picker);
    ui->set_mini_state(MiniState::Tile);
    REQUIRE_FALSE(ui->get_end_hud_visible());

    REQUIRE(keys->execute(mpvx::Action::ToggleAutoplay, KeyContext{AppViewMode::Picker, MiniState::Hidden, false, false, false}));
    REQUIRE(toggled_autoplay == 1);
}

TEST_CASE("File semantics", "[keymap][config]") {
    const auto defaults = mpvx::Keymap::defaults();
    SECTION("absent key keeps the default; [] unbinds; 3 chords keep the first 2") {
        const auto r = mpvx::parse_config(
            "[keybinds]\ntoggle_mute = []\nnext = [\"Shift+N\", \"Ctrl+Right\", \"Alt+N\"]\n");
        REQUIRE(r.config.keybinds[Action::PlayPause] == defaults[Action::PlayPause]);
        REQUIRE(r.config.keybinds[Action::ToggleMute].empty());
        REQUIRE(r.config.keybinds[Action::Next] == mpvx::Bindings{chord("Shift+N"), chord("Ctrl+Right")});
        REQUIRE(mpvx::count_errors_or_warnings(r.problems) == 1);
        const std::string s = mpvx::serialize_config(r.config, r.passthrough);
        REQUIRE(s.find("[keybinds]\nnext = [\"Shift+N\", \"Ctrl+Right\"]\ntoggle_mute = []\n") != std::string::npos);
        const auto r2 = mpvx::parse_config(s);
        REQUIRE(r2.problems.empty());
        REQUIRE(r2.config.keybinds == r.config.keybinds);
    }
    SECTION("one chord on two actions in overlapping contexts: the later entry wins") {
        const auto r = mpvx::parse_config("[keybinds]\nstop = [\"S\"]\nnext = [\"S\", \"N\"]\n");
        REQUIRE(r.config.keybinds[Action::Stop].empty());
        REQUIRE(r.config.keybinds[Action::Next] == mpvx::Bindings{chord("S"), chord("N")});
        REQUIRE(mpvx::count_errors_or_warnings(r.problems) == 1);
    }
    SECTION("an action left at its defaults loses a chord the file gives away") {
        const auto r = mpvx::parse_config("[keybinds]\nplay_pause = [\"M\"]\n");
        REQUIRE(r.config.keybinds[Action::ToggleMute].empty());
        REQUIRE_FALSE(mpvx::has_errors_or_warnings(r.problems));
        const std::string s = mpvx::serialize_config(r.config, r.passthrough);
        const auto r2 = mpvx::parse_config(s);
        REQUIRE(r2.problems.empty());
        REQUIRE(r2.config == r.config);
    }
    SECTION("unknown actions are passed through; malformed chords are reported") {
        const auto r = mpvx::parse_config("[keybinds]\nfuture_action = [\"X\"]\nstop = [\"Crtl+S\", \"S\"]\nnext = 5\n");
        REQUIRE(r.passthrough.size() == 1);
        REQUIRE(r.config.keybinds[Action::Stop] == mpvx::Bindings{chord("S")});
        REQUIRE(r.config.keybinds[Action::Next] == defaults[Action::Next]);
        std::size_t errs = 0;
        for (const auto& p : r.problems) errs += p.severity == mpvx::Severity::Error;
        REQUIRE(errs == 2);
        const std::string s = mpvx::serialize_config(r.config, r.passthrough);
        REQUIRE(s.find("future_action = [\"X\"]") != std::string::npos);
    }
}

TEST_CASE("Zero allocations in resolve", "[keymap]") {
#if !defined(MPVX_COUNTING_ALLOCATOR)
    SKIP("allocation counting is disabled under AddressSanitizer");
#endif
    mpvx::KeyDispatcher d;
    d.rebuild(mpvx::Keymap::defaults());
    const KeyChord chords[] = {chord("Space"), chord("Ctrl+B"), chord("Left"), chord("Q"), chord("Ctrl+,")};
    std::size_t hits = 0;
    g_allocs.store(0);
    g_count_allocs.store(true);
    for (int i = 0; i < 100000; ++i) {
        const KeyChord c = chords[i % 5];
        hits += d.resolve(c, (i & 1) ? kPlayer : kPickerMini, false).has_value();
    }
    g_count_allocs.store(false);
    REQUIRE(g_allocs.load() == 0);
    REQUIRE(hits > 0);
}

TEST_CASE("Keymap benchmarks", "[!benchmark][keymap]") {
    mpvx::KeyDispatcher d;
    d.rebuild(mpvx::Keymap::defaults());
    const KeyChord space = chord("Space");
    const KeyChord miss = chord("Ctrl+Alt+Q");
    BENCHMARK("KeyDispatcher::resolve hit (picker + mini)") { return d.resolve(space, kPickerMini, false); };
    BENCHMARK("KeyDispatcher::resolve miss (picker + mini)") { return d.resolve(miss, kPickerMini, false); };
    BENCHMARK("normalize_key + resolve") {
        return d.resolve(*mpvx::normalize_key("k", false, false, false, false), kPlayer, false);
    };
}
