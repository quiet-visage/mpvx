#pragma once

// The portable app (docs/android-port-spec.md §3.5): builds the config store, player, video
// output, library and controllers, binds every UI callback and runs the Slint event loop.
// Each platform's composition root (src/platform/<p>/main.cpp or entry.cpp) constructs the
// platform pieces, fills AppPorts and calls run().

#include "mpvx/config.hpp"
#include "mpvx/plugin.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

struct mpv_handle;

namespace mpvx {
class LibrarySource;
struct PlayerOptions;
} // namespace mpvx

namespace mpvx::app {

class RendererBoot;

// Commands the platform sends into the running app. All of them run on the GUI thread (post
// them with slint::invoke_from_event_loop). Filled by run() before the event loop starts.
struct AppControl {
    // Opens a file, URL or content:// URI as if picked in the app (VIEW/SEND intents).
    std::function<void(std::string target)> open;
    // The app is leaving the foreground (Activity.onPause, spec §5.2): progress is flushed
    // durably and playback pauses unless `keep_playing` (picture-in-picture).
    std::function<void(bool keep_playing)> app_paused;
    // The app is no longer visible and may be killed without destructors (Activity.onStop):
    // everything that only lives in memory is written out (state.toml, config). Playback pauses
    // unless `keep_playing` (background audio, spec §5.4); the video track is already released
    // with the surface.
    std::function<void(bool keep_playing)> app_stopped;
    // Low memory (onTrimMemory): drop caches that can be rebuilt.
    std::function<void()> trim_memory;
    // Picture-in-picture entered or left (spec §8.6).
    std::function<void(bool in_pip)> pip_changed;
    // Pauses playback (headphones unplugged, audio focus lost; spec §5.4); stops an autoplay
    // countdown too.
    std::function<void()> pause;
    // Play (true) or pause (false): picture-in-picture, notification and lock-screen buttons,
    // audio focus regained. A no-op when already in that state or nothing is loaded.
    std::function<void(bool playing)> set_playing;
    // The platform's default library root changed (media permission granted): the library is
    // rebuilt if it uses the default root.
    std::function<void()> default_root_changed;
};

struct AppPorts {
    // Desktop renderer policy and crash guard (renderer_policy.hpp): called before any Slint
    // object exists. Empty where the windowing backend is fixed (Android).
    std::function<std::shared_ptr<RendererBoot>(const std::filesystem::path& state_path, const State& state)>
        boot_renderer;
    // Label for Settings › About when there is no RendererBoot.
    std::string renderer_label;
    // Notice shown when no file picker is available (DialogStatus::Unavailable).
    std::string no_picker_hint;
    // Platform mpv options on top of the config's (hwdec, ao, cache sizes, debug overrides).
    std::function<void(PlayerOptions&)> adjust_player_options;
    // Called with every mpv handle the app creates (player and thumbnail extractors), right
    // after mpv_initialize: registers platform stream protocols such as content://.
    std::function<void(mpv_handle*)> register_protocols;
    // Library sources for root URIs the portable code does not handle (content:// trees).
    std::function<std::shared_ptr<LibrarySource>(std::string_view uri)> source_factory;
    // Plugins (docs/plugin-system-spec.md): what only the platform knows of the options; run()
    // fills in the user's folders and switches. Unset: none are loaded.
    std::optional<plugin::HostOptions> plugins;
    // Touch-first layout (Theme.touch-mode, spec §8.1).
    bool touch_mode{false};

    // App -> platform notifications (GUI thread). Optional.
    // Playback started or stopped (keep-screen-on, audio focus, PiP actions).
    std::function<void(bool playing)> playing_changed;
    // Display aspect of the current video, 0 when there is none (PiP aspect ratio).
    std::function<void(double aspect)> video_aspect_changed;
    // The player view is shown or hidden (PiP is offered only from the player).
    std::function<void(bool in_player)> player_view_changed;
    // Brightness gesture (spec §8.3): change of the window's brightness, -1 .. 1 of the range.
    std::function<void(float delta)> adjust_brightness;
    // Title of what is playing (media notification).
    std::function<void(const std::string& title)> media_title_changed;
    // playback.background_audio, at startup and whenever it changes (spec §5.4).
    std::function<void(bool enabled)> background_audio_changed;
    // The player's headphones button: keep only the sound playing and leave the app. Empty
    // where there is no background playback; the button is hidden then.
    std::function<void()> play_audio_in_background;

    // Called once on the GUI thread when the app is wired, before the event loop runs.
    std::function<void(AppControl control)> on_ready;
};

struct AppArgs {
    // Played at startup instead of showing the library (CLI argument, launch intent).
    std::string open_target;
};

// Runs the app until the event loop ends. Returns the process exit code.
int run(AppPorts& ports, const AppArgs& args);

} // namespace mpvx::app
