#include "app/config_bridge.hpp"

#include "mpvx/reflect.hpp"

#include <algorithm>

namespace mpvx::app {

std::string join_languages(const std::vector<std::string>& codes) {
    std::string out;
    for (std::size_t i = 0; i < codes.size(); ++i) {
        if (i) out += ',';
        out += codes[i];
    }
    return out;
}

PlayerOptions player_options(const Config& cfg, const State& state) {
    PlayerOptions o;
    o.hwdec = std::string(enum_name(cfg.video.hwdec));
    o.aspect = std::string(enum_name(cfg.video.aspect));
    o.alang = join_languages(cfg.audio.languages);
    o.slang = join_languages(cfg.subtitles.languages);
    o.sub_auto = std::string(enum_name(cfg.subtitles.auto_load));
    o.sub_visible = cfg.subtitles.visible;
    o.speed = cfg.playback.speed;
    o.volume_max = cfg.playback.volume_max == VolumeMax::Boost ? 150.0 : 100.0;
    o.volume = cfg.playback.remember_volume ? std::min(state.player.volume, o.volume_max) : 100.0;
    return o;
}

void apply_preferences(MainWindow& ui, const Config& cfg) {
    // Appearance (docs/glass-visual-language-ui-spec.md §4.1). A mode change is a one-frame
    // cut: Theme.switching zeroes the motion tokens so no surface fades on its own (§14 E15).
    auto& theme = ui.global<Theme>();
    const int appearance = static_cast<int>(cfg.interface.appearance);
    if (theme.get_appearance() != appearance) {
        theme.set_switching(true);
        theme.set_appearance(appearance);  // app-window.slint clears `switching` a frame later
    }
    theme.set_reduce_transparency(cfg.interface.reduce_transparency);
    theme.set_ambient_enabled(cfg.interface.ambient_glow);
    ui.set_hud_hide_delay_ms(cfg.interface.hud_hide_delay_ms);
    ui.set_seek_step(static_cast<float>(cfg.playback.seek_step_s));
    ui.set_volume_step(static_cast<float>(cfg.playback.volume_step));
    ui.set_volume_max(cfg.playback.volume_max == VolumeMax::Boost ? 150.0f : 100.0f);
}

void apply_session_defaults(MainWindow& ui, const Config& cfg) {
    ui.set_playback_speed(static_cast<float>(cfg.playback.speed));
    ui.set_hwdec_mode(slint::SharedString(enum_name(cfg.video.hwdec)));
    ui.set_aspect_ratio(slint::SharedString(enum_name(cfg.video.aspect)));
    ui.set_mini_fps_cap(cfg.mini.fps_cap == FpsCap::Fps30);
    ui.set_loop_mode(enum_cast<::LoopMode>(cfg.playback.loop_mode));
}

void apply_state(MainWindow& ui, const Config& cfg, const State& state) {
    if (cfg.interface.remember_sidebar) ui.set_sidebar_open(state.interface.sidebar_open);
    const Corner corner = cfg.mini.corner_follows_last ? state.mini.corner : cfg.mini.corner;
    ui.set_mini_corner(enum_cast<::MiniCorner>(corner));
    if (state.window.width > 0 && state.window.height > 0) {
        ui.window().set_size(slint::LogicalSize({static_cast<float>(state.window.width),
                                                 static_cast<float>(state.window.height)}));
    }
    if (state.window.maximized) {
        ui.window().set_maximized(true);
        ui.set_is_maximized(true);
    }
}

State capture_state(MainWindow& ui, const Player& player, State s) {
    s.player.volume = std::clamp(player.volume(), 0.0, 150.0);
    s.interface.sidebar_open = ui.get_sidebar_open();
    s.mini.corner = enum_cast<Corner>(ui.get_mini_corner());
    auto& win = ui.window();
    s.window.maximized = win.is_maximized();
    if (!win.is_maximized() && !win.is_fullscreen()) {
        const float scale = win.scale_factor() > 0.0f ? win.scale_factor() : 1.0f;
        const auto phys = win.size();
        s.window.width = std::clamp(static_cast<int>(static_cast<float>(phys.width) / scale + 0.5f), 0, 16384);
        s.window.height = std::clamp(static_cast<int>(static_cast<float>(phys.height) / scale + 0.5f), 0, 16384);
    }
    return s;
}

ConfigPersistence::ConfigPersistence(std::shared_ptr<ConfigStore> store, std::shared_ptr<LibraryService> library)
    : store_(std::move(store))
    , library_(std::move(library)) {}

void ConfigPersistence::schedule() {
    timer_.start(slint::TimerMode::SingleShot, kDebounce, [this]() { flush(); });
}

void ConfigPersistence::cancel() { timer_.stop(); }

void ConfigPersistence::flush() {
    timer_.stop();
    if (!store_->dirty() || store_->mode().read_only) return;
    const auto& path = store_->path();
    if (auto backup = store_->take_backup()) {
        library_->write_file(std::filesystem::path(path.string() + ".bak"), std::move(*backup));
    }
    library_->write_file(path, store_->take_serialized());
    ++writes_;
}

} // namespace mpvx::app
