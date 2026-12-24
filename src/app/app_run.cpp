// The portable app (docs/android-port-spec.md §3.5). Formerly src/main.cpp; the Linux entry is
// now src/platform/linux/main.cpp and the Android entry src/platform/android/entry.cpp.
#include "app/app_run.hpp"

#include "app-window.h"
#include "app/config_bridge.hpp"
#include "app/end_hud_controller.hpp"
#include "app/key_controller.hpp"
#include "app/mini_player_controller.hpp"
#include "app/picker_ui_controller.hpp"
#include "app/playlist_controller.hpp"
#include "app/queue_builder.hpp"
#include "app/queue_controller.hpp"
#include "app/renderer_policy.hpp"
#include "app/settings_controller.hpp"
#include "app/cloud_controller.hpp"
#if MPVX_HAS_PLUGINS
#include "app/plugin_app.hpp"
#endif
#include "app/video_output.hpp"
#include "fs_util.hpp"
#include "mpvx/config.hpp"
#include "mpvx/core.hpp"
#include "mpvx/library.hpp"
#include "mpvx/media_meta.hpp"
#include "mpvx/player.hpp"
#include "mpvx/playlists.hpp"
#include "mpvx/queue.hpp"
#include "mpvx/reflect.hpp"
#include "mpvx/remote_uri.hpp"
#include "mpvx/platform/debug_flag.hpp"
#include "mpvx/platform/desktop.hpp"
#include "mpvx/platform/paths.hpp"
#include "mpvx/renderer.hpp"
#include "mpvx/thread_check.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <memory>
#include <optional>
#include <print>
#include <ranges>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// A file or folder picker could not be shown at all (no portal, zenity or kdialog). Callable
// from the dialog thread: the toast is posted to the GUI thread.
void show_no_picker_toast(std::weak_ptr<mpvx::app::SettingsController> settings_weak, std::string hint) {
    slint::invoke_from_event_loop([settings_weak = std::move(settings_weak), hint = std::move(hint)]() {
        if (auto s = settings_weak.lock()) {
            s->show_notice(hint.empty() ? std::string("No file picker is available.") : hint);
        }
    });
}

} // namespace

int mpvx::app::run(AppPorts& ports, const AppArgs& args) {
    std::println("[{}] Starting {} v{} (C++26)", mpvx::APP_NAME, mpvx::APP_NAME, mpvx::APP_VERSION);
    const mpvx::platform::AppDirs& dirs = mpvx::platform::Paths{}.dirs();
    const std::string no_picker_hint = ports.no_picker_hint;

#if MPVX_HAS_PLUGINS
    // Before the config and the history, which may hold addresses of installed plugins.
    if (ports.plugins) mpvx::plugin::install_saved_schemes(dirs.state);
#endif

    // Configuration is loaded before the window exists: the values are needed for the first
    // frame, and a broken file never blocks startup (docs/configuration-ui-spec.md §9.2).
    const auto config_path = dirs.config / "config.toml";
    const auto state_path = dirs.state / "state.toml";
    auto config_store = std::make_shared<mpvx::ConfigStore>(mpvx::load_config(config_path), config_path);
    const mpvx::State initial_state = mpvx::load_state(state_path).state;
    for (const auto& p : config_store->problems()) {
        if (p.severity == mpvx::Severity::Info) continue;
        std::println(stderr, "[mpvx] {}:{}:{}: {}{}{}", config_path.string(), p.line, p.column, p.key,
                     p.key.empty() ? "" : ": ", p.message);
    }
    if (config_store->mode().read_only) {
        std::println(stderr, "[mpvx] Settings changes apply to this session only: {}", config_store->mode().reason);
    }
    const mpvx::Config& cfg = config_store->config();

    // Renderer policy (docs/glass-visual-language-ui-spec.md §3.2): must run before any Slint
    // object exists, because select_backend() only works before the first window.
    // Empty where the windowing backend is fixed (Android).
    std::shared_ptr<mpvx::app::RendererBoot> renderer_boot =
        ports.boot_renderer ? ports.boot_renderer(state_path, initial_state) : nullptr;

    auto main_window = MainWindow::create();
    auto ui_weak = slint::ComponentWeakHandle(main_window);
    main_window->global<Theme>().set_touch_mode(ports.touch_mode);
    mpvx::mark_gui_thread();  // thread-affinity guardrail (MPVX_ASSERT_GUI_THREAD)

    auto player = std::make_shared<mpvx::Player>();
    auto library = std::make_shared<mpvx::LibraryService>();
    auto picker_ui = std::make_shared<PickerUiController>(main_window);
    auto active_media_path = std::make_shared<std::string>();
    auto queue = std::make_shared<mpvx::PlaybackQueue>();
    picker_ui->set_library(library);
    picker_ui->set_active_media_path(active_media_path);

#if MPVX_HAS_CLOUD
    // Google Drive (docs/google-drive-spec.md §3): created before any mpv handle, because the
    // player and the thumbnail extractors register gdrive:// right after mpv_initialize.
    mpvx::cloud::CloudOptions cloud_options;
    cloud_options.state_dir = dirs.state;
    cloud_options.cache_dir = dirs.cache;
    auto cloud = mpvx::cloud::CloudService::create(std::move(cloud_options));
    auto cloud_enabled = std::make_shared<std::atomic<bool>>(cfg.cloud.enabled);
#endif
#if MPVX_HAS_PLUGINS
    // Before any mpv handle too, for the address types of plugins. No plugin runs yet.
    std::shared_ptr<mpvx::app::PluginApp> plugins;
    if (ports.plugins) {
        mpvx::plugin::HostOptions options = *ports.plugins;
        mpvx::app::use_profile(options, dirs, *config_store);
#if MPVX_HAS_CLOUD
        options.app_schemes.emplace_back("gdrive");
#endif
        plugins = mpvx::app::PluginApp::create({.player = player,
                                                .library = library,
                                                .queue = queue,
                                                .config = config_store,
                                                .options = std::move(options),
                                                .default_root = []() { return mpvx::resolve_xdg_videos_dir(); }});
    }
#endif
    // Library folders and addresses that aren't local files. Weak: the library must not keep alive
    // what uses it.
    library->set_source_factory([platform_sources = ports.source_factory
#if MPVX_HAS_CLOUD
                                 , cloud, cloud_enabled
#endif
#if MPVX_HAS_PLUGINS
                                 , plugins_weak = std::weak_ptr(plugins)
#endif
    ](std::string_view uri) -> std::shared_ptr<mpvx::LibrarySource> {
        std::shared_ptr<mpvx::LibrarySource> source;
#if MPVX_HAS_CLOUD
        if (mpvx::is_gdrive_uri(uri)) {
            if (cloud_enabled->load()) source = cloud->make_source(uri);  // otherwise kept, but not scanned
            return source;
        }
#endif
#if MPVX_HAS_PLUGINS
        if (const auto p = plugins_weak.lock()) source = p->make_source(uri);
#endif
        if (!source && platform_sources) source = platform_sources(uri);
        return source;
    });
    const auto register_protocols = [platform_protocols = ports.register_protocols
#if MPVX_HAS_CLOUD
                                     , cloud
#endif
#if MPVX_HAS_PLUGINS
                                     , plugins_weak = std::weak_ptr(plugins)
#endif
    ](mpv_handle* h, [[maybe_unused]] bool is_player) {
#if MPVX_HAS_CLOUD
        cloud->register_gdrive(h, is_player);
#endif
#if MPVX_HAS_PLUGINS
        if (const auto p = plugins_weak.lock()) p->register_schemes(h, is_player);
#endif
        if (platform_protocols) platform_protocols(h);
    };
    library->set_mpv_handle_hook([register_protocols](mpv_handle* h) { register_protocols(h, /*is_player=*/false); });
    auto player_opts = mpvx::app::player_options(cfg, initial_state);
    if (ports.adjust_player_options) ports.adjust_player_options(player_opts);
    player_opts.on_handle_created = [register_protocols](mpv_handle* h) { register_protocols(h, /*is_player=*/true); };
    auto init_res = player->initialize(player_opts);
    if (!init_res.has_value()) {
        std::println(stderr, "[mpvx] Error: Could not initialize MPV core: {}", init_res.error().message);
        if (renderer_boot) {
            // Not a renderer crash: put the state back as loaded, or the next launch would take the
            // leftover sentinel for one and fall back to a slower renderer.
            renderer_boot->finish_clean();
            (void)mpvx::write_file_atomic(state_path, mpvx::serialize_state(initial_state), /*durable=*/false);
        }
#if MPVX_HAS_PLUGINS
        if (plugins) {
            plugins->begin_shutdown();
            plugins->shutdown();
        }
#endif
#if MPVX_HAS_CLOUD
        cloud->shutdown();
#endif
        return 1;
    }
    // Video output (spec §5.3.1): software frames on desktop, mpv's GL renderer on Android.
    auto renderer = mpvx::app::VideoOutput::create(player->handle(), ui_weak);

    // Initialize LibraryService off the GUI thread (Zero UI Locks)
    mpvx::LibraryServiceCallbacks lib_callbacks;
    lib_callbacks.on_snapshot = [picker_ui](std::shared_ptr<const mpvx::LibraryViewSnapshot> snap) {
        picker_ui->apply_snapshot(snap);
    };
    lib_callbacks.on_thumbnail_updates = [picker_ui](std::vector<mpvx::ThumbnailUpdate> updates) {
        picker_ui->apply_thumbnail_updates(std::move(updates));
    };
    // Hero still (glass spec §9.2): produced on the thumbnail worker, applied on the GUI thread.
    lib_callbacks.on_hero_still = [picker_ui](uint64_t key, slint::SharedPixelBuffer<slint::Rgba8Pixel> pixels) {
        slint::invoke_from_event_loop([picker_ui, key, pixels = std::move(pixels)]() mutable {
            picker_ui->apply_hero_still(key, std::move(pixels));
        });
    };
    std::weak_ptr<mpvx::LibraryService> lib_weak = library;
    lib_callbacks.on_schedule_ui_flush = [lib_weak]() {
        slint::invoke_from_event_loop([lib_weak]() {
            if (auto lib = lib_weak.lock()) {
                lib->flush_pending_updates_on_gui_thread();
            }
        });
    };
#if MPVX_HAS_PLUGINS
    lib_callbacks.on_changed = [plugins_weak = std::weak_ptr(plugins)]() {
        slint::invoke_from_event_loop([plugins_weak]() {
            if (const auto p = plugins_weak.lock()) p->library_changed();
        });
    };
#endif
    // Before the first scan: thumbnails and watch-history policy must hold from the first frame.
    if (!cfg.library.thumbnails) library->set_thumbnails_enabled(false);
    library->set_watch_history_config(mpvx::app::watch_history_config(cfg));
    // Saved playlists (docs/playlists-queue-spec.md §5.2): user data under $XDG_DATA_HOME. The
    // library reads them for playlist views (§7.6), so the store exists before its first scan.
    auto playlist_store = std::make_shared<mpvx::PlaylistStore>(mpvx::PlaylistStore::Options{
        .dir = dirs.data / "playlists",
        .post = [](std::function<void()> fn) { slint::invoke_from_event_loop(std::move(fn)); },
        .coalesce = std::chrono::milliseconds(500),
        .now_ms = {},
    });
    library->set_playlist_reader(playlist_store);
    library->initialize(std::move(lib_callbacks), cfg.library.roots);
    (void)player->set_loop_mode(mpvx::enum_cast<mpvx::LoopMode>(cfg.playback.loop_mode));

    // Watch queue, End-of-video HUD and Autoplay (docs/playlists-queue-spec.md §3, §4). mpvx owns
    // the queue; mpv only ever holds the current file. GUI-thread only.
    // Filled once start_playback exists: move through the queue (+1 Next, -1 Previous).
    auto queue_step = std::make_shared<std::function<void(int)>>();
    auto queue_wraps = [player]() { return player->loop_mode() == mpvx::LoopMode::Playlist; };
    auto end_hud = std::make_shared<mpvx::app::EndHudController>(
        ui_weak,
        mpvx::app::EndHudController::Hooks{
            .autoplay = [config_store]() { return config_store->config().playback.autoplay; },
            .autoplay_delay_s = [config_store]() { return config_store->config().playback.autoplay_delay; },
            .has_next = [queue, queue_wraps]() { return queue->peek_next(queue_wraps()) != nullptr; },
            .next_title =
                [queue, queue_wraps]() {
                    const auto* n = queue->peek_next(queue_wraps());
                    return n ? n->title : std::string();
                },
            .in_pill =
                [ui_weak]() {
                    auto ui = ui_weak.lock();
                    return ui && (*ui)->get_mini_state() == MiniState::Pill;
                },
            .play_next =
                [queue_step]() {
                    if (*queue_step) (*queue_step)(+1);
                },
        });
    // Up Next (§3.9): filled once the play path exists.
    auto queue_ui = std::make_shared<std::shared_ptr<mpvx::app::QueueController>>();
    // Next / Previous availability and titles for the controls bar (§3.2), the HUD and Up Next.
    // A URL mpv expanded itself keeps mpv's own playlist navigation (§3.6).
    auto sync_queue_ui = std::make_shared<std::function<void()>>(
        [ui_weak, queue, player, queue_wraps, end_hud, queue_ui]() {
            auto ui = ui_weak.lock();
            if (!ui) return;
            const bool mpv_list = player->playlist_count() > 1;
            const auto* next = queue->peek_next(queue_wraps());
            const auto* prev = queue->peek_prev();
            (*ui)->set_has_next(mpv_list || next != nullptr);
            (*ui)->set_has_prev(prev != nullptr);
            (*ui)->set_next_title(slint::SharedString(next ? next->title : std::string()));
            (*ui)->set_prev_title(slint::SharedString(prev ? prev->title : std::string()));
            end_hud->on_queue_changed();
            if (auto q = *queue_ui) q->refresh();
        });
    // Filled once the play path exists (PlaylistController needs start_playback).
    auto playlists_ui = std::make_shared<std::shared_ptr<mpvx::app::PlaylistController>>();
    auto set_autoplay = [config_store](bool on) {
        if (auto fid = mpvx::find_config_field("playback", "autoplay")) (void)config_store->set(*fid, mpvx::FieldValue{on});
    };

    auto config_persistence = std::make_shared<mpvx::app::ConfigPersistence>(config_store, library);
    config_store->on_dirty = [config_persistence]() { config_persistence->schedule(); };

    // Settings › Cloud, folder browser, save dialog, transfers (docs/google-drive-spec.md §8.2).
    auto settings_holder = std::make_shared<std::weak_ptr<mpvx::app::SettingsController>>();
    mpvx::app::CloudControllerDeps cloud_deps{
        .pick_json_file =
            [library](std::function<void(mpvx::DialogResult)> done) {
                mpvx::DialogRequest req{.title = "Import client_secret.json",
                                        .directory = false,
                                        .start_dir = {},
                                        .filters = {{"OAuth client (JSON)", {"*.json"}}}};
                library->open_media_file_dialog(std::move(req), [done = std::move(done)](mpvx::DialogResult r) {
                    slint::invoke_from_event_loop([done, r = std::move(r)]() { done(r); });
                });
            },
#if MPVX_HAS_CLOUD
        .open_url = [](const std::string& url) { mpvx::cloud::open_external(url); },
#else
        .open_url = [library](const std::string& url) { library->open_path(url); },
#endif
        .play = {},  // set below, once the play path exists
        .current_media_url =
            [active_media_path]() {
                const std::string& p = *active_media_path;
                return p.starts_with("http://") || p.starts_with("https://") ? p : std::string();
            },
        .current_ytdl_json = [player]() { return player->ytdl_json(); },
        .current_ytdl_format = [player]() { return player->ytdl_format(); },
        .notify =
            [settings_holder](std::string text) {
                if (auto s = settings_holder->lock()) s->show_notice(std::move(text));
            },
        .desktop_notify = [](const std::string& t, const std::string& b) { mpvx::platform::desktop_notify("mpvx-transfer", t, b); },
        .window_unfocused =
            [ui_weak]() {
                auto ui = ui_weak.lock();
                return ui && (*ui)->window().is_minimized();
            },
        .roots_needing_sign_in = [library]() { return library->roots_needing_sign_in(); },
        .library_changed = [library]() { library->request_refresh(); },
        .default_library_root = []() { return mpvx::resolve_xdg_videos_dir(); },
    };
    auto play_uri = std::make_shared<std::function<void(const std::string&)>>();
    cloud_deps.play = [play_uri](const std::string& uri) {
        if (*play_uri) (*play_uri)(uri);
    };
#if MPVX_HAS_CLOUD
    auto cloud_controller = mpvx::app::CloudController::install(main_window, cloud, config_store, std::move(cloud_deps));
#else
    auto cloud_controller = mpvx::app::CloudController::install(main_window, config_store, std::move(cloud_deps));
#endif
    cloud_controller->apply_config(cfg);

    // Settings view (spec §3, §5): every side effect that needs the player, library or
    // renderer goes through this runtime table.
    mpvx::app::SettingsRuntime settings_runtime{
        .set_mpv_property = [player](std::string_view name, std::string value) {
            (void)player->set_property_async(name, value);
        },
        .set_loop_mode = [player](mpvx::LoopModeSetting m) {
            (void)player->set_loop_mode(mpvx::enum_cast<mpvx::LoopMode>(m));
        },
        .set_library_roots =
            [library, ui_weak
#if MPVX_HAS_PLUGINS
             , plugins
#endif
        ](const std::vector<std::string>& roots) {
                library->set_roots(roots);
                if (auto ui = ui_weak.lock()) (*ui)->set_library_root_missing(library->all_roots_missing());
#if MPVX_HAS_PLUGINS
                if (plugins) plugins->sources().roots_changed();
#endif
            },
        .default_library_root = []() { return mpvx::resolve_xdg_videos_dir(); },
#if MPVX_HAS_CLOUD
        .pick_drive_folder = [cloud_controller](std::function<void(std::string)> done) {
            cloud_controller->pick_drive_folder(std::move(done));
        },
        .drive_folder_available =
            [cloud, cloud_enabled]() {
                if (!cloud_enabled->load()) return false;
                const auto accts = cloud->accounts();
                return std::ranges::any_of(accts, [](const mpvx::cloud::Account& a) {
                    return a.state == mpvx::cloud::AccountState::Connected && (a.can_read || a.can_write);
                });
            },
        .describe_drive_root = [cloud_controller](std::string_view uri) { return cloud_controller->describe_root(uri); },
        .set_cloud_config =
            [cloud_controller, cloud_enabled, library, config_store](const mpvx::CloudConfig& c) {
                cloud_controller->apply_config(config_store->config());
                if (cloud_enabled->exchange(c.enabled) != c.enabled) library->set_roots(config_store->config().library.roots);
            },
        .cloud_summary = [cloud_controller]() { return cloud_controller->settings_summary(); },
#else
        .pick_drive_folder = {},
        .drive_folder_available = {},
        .describe_drive_root = {},
        .set_cloud_config = {},
        .cloud_summary = {},
#endif
#if MPVX_HAS_PLUGINS
        .describe_plugin_root = [plugins](std::string_view uri) {
            std::optional<mpvx::app::RootDescription> out;
            if (plugins) out = plugins->sources().describe(uri);
            return out;
        },
        .plugins_summary = plugins ? std::function<std::string()>([plugins]() {
            return plugins->controller() ? plugins->controller()->summary() : std::string();
        }) : nullptr,
        .plugins_opened = [plugins]() {
            if (plugins && plugins->controller()) plugins->controller()->page_opened();
        },
        .browser_changed = [plugins]() {
            if (plugins) plugins->browser_changed();
        },
        .config_replaced = [plugins]() {
            if (!plugins) return;
            if (plugins->controller()) plugins->controller()->apply_config();
            plugins->sources().roots_changed();
        },
#else
        .describe_plugin_root = {},
        .plugins_summary = {},
        .plugins_opened = {},
        .browser_changed = {},
        .config_replaced = {},
#endif
        .set_thumbnails_enabled =
            [library, picker_ui](bool on) {
                // Re-enabled: the refreshed snapshot must ask for the hero still again.
                if (on) picker_ui->invalidate_hero();
                library->set_thumbnails_enabled(on);
            },
        .set_watch_history_config =
            [library](const mpvx::WatchHistoryConfig& whc) {
                library->set_watch_history_config(whc);
            },
        .prune_missing_watch_history =
            [library](std::function<void(std::size_t)> done) {
                library->prune_missing_watch_history([done = std::move(done)](std::size_t removed) {
                    slint::invoke_from_event_loop([done, removed]() {
                        if (done) done(removed);
                    });
                });
            },
        .clear_watch_history =
            [library, picker_ui]() {
                picker_ui->unpin_hero();
                library->clear_watch_history();
            },
        .clear_thumbnail_cache =
            [library, picker_ui]() {
                picker_ui->drop_offscreen_thumbnails();
                library->clear_thumbnail_cache();
            },
        .query_thumbnail_cache_size =
            [library](std::function<void(uint64_t)> done) {
                library->request_thumbnail_cache_size([done = std::move(done)](uint64_t bytes) {
                    slint::invoke_from_event_loop([done, bytes]() { done(bytes); });
                });
            },
        .pick_folder =
            [library](std::function<void(mpvx::DialogResult)> done) {
                library->open_external_folder_dialog([done = std::move(done)](mpvx::DialogResult result) {
                    slint::invoke_from_event_loop([done, result = std::move(result)]() { done(result); });
                });
            },
        .open_config_file =
            [library](const std::filesystem::path& path, std::string content) {
                // On T3, in order with the debounced config save: create if missing, then xdg-open.
                library->open_file_creating(path, std::move(content));
            },
        .set_video_handoff_paused =
            [renderer](bool paused) {
                renderer->set_handoff_paused(paused);
                if (!paused) renderer->request_redraw();
            },
        .retry_gpu_renderer =
            [renderer_boot]() {
                if (renderer_boot) renderer_boot->reset_to_gpu();
            },
        .autoplay_changed = [end_hud](bool on) { end_hud->on_autoplay_changed(on); },
        .background_audio_changed =
            [ui_weak, has_button = static_cast<bool>(ports.play_audio_in_background),
             notify = ports.background_audio_changed](bool on) {
                // The headphones button is the on-demand version of the setting (spec §5.4).
                if (auto ui = ui_weak.lock()) (*ui)->set_background_audio_button(has_button && !on);
                if (notify) notify(on);
            },
        .no_picker_hint = no_picker_hint,
    };
    auto settings = mpvx::app::SettingsController::install(main_window, config_store, config_persistence,
                                                           std::move(settings_runtime));
    *settings_holder = settings;

    // Keyboard: the C++ keymap replaces the former Slint if-chain (spec §8.7).
    std::weak_ptr<mpvx::app::SettingsController> settings_weak = settings;
    auto keys = mpvx::app::KeyController::install(
        main_window, cfg.keybinds,
        {.default_speed = [config_store]() { return config_store->config().playback.speed; },
         .open_settings =
             [settings_weak]() {
                 if (auto s = settings_weak.lock()) s->open(mpvx::SettingsPage::Overview);
             },
         .back_in_settings =
             [settings_weak]() {
                 auto s = settings_weak.lock();
                 if (s) s->close();
                 return s != nullptr;
             },
         .toggle_autoplay =
             [config_store, set_autoplay, settings_weak]() {
                 const bool on = !config_store->config().playback.autoplay;
                 set_autoplay(on);
                 if (auto s = settings_weak.lock()) s->show_notice(on ? "Autoplay on" : "Autoplay off");
             },
         .dismiss_end_hud =
             [end_hud, ui_weak]() {
                 auto ui = ui_weak.lock();
                 if (!ui || !(*ui)->get_end_hud_visible()) return false;
                 end_hud->dismiss();
                 return true;
             },
         .add_to_playlist =
             [playlists_ui](bool quick) {
                 if (auto c = *playlists_ui) quick ? c->quick_add() : c->open_popover("");
             },
         .toggle_queue =
             [queue_ui, ui_weak](bool mini) {
                 if (auto ui = ui_weak.lock()) (*ui)->set_queue_anchor_kind(mini ? 1 : 0);
                 if (auto q = *queue_ui) q->toggle();
             },
#if MPVX_HAS_PLUGINS
         .run_command =
             [plugins](const mpvx::app::CommandKey& command) {
                 if (plugins && plugins->controller()) plugins->controller()->run_shortcut(command);
             },
#else
         .run_command = {},
#endif
        });
    settings->keybinds().on_commands_changed = [keys](const std::vector<mpvx::app::CommandKey>& commands) { keys->set_commands(commands); };
    // The playlist empty state names the user's Add-to-playlist key (§5.6).
    // Weak: both callbacks below are owned by the store itself.
    auto refresh_playlist_hint = [ui_weak, store_weak = std::weak_ptr(config_store)]() {
        auto ui = ui_weak.lock();
        auto store = store_weak.lock();
        if (!ui || !store) return;
        const auto& b = store->config().keybinds[mpvx::Action::AddToPlaylist];
        (*ui)->set_add_to_playlist_hint(slint::SharedString(b.empty() ? std::string("the Add to playlist key")
                                                                      : mpvx::format_chord(b.front())));
    };
    refresh_playlist_hint();
    // Every surface that shows a shortcut follows the keymap: the dispatcher, the Keybinds
    // rows, the App Menu list and the tooltip hints (§6.8).
    config_store->on_keymap_changed = [keys, settings_weak, store_weak = std::weak_ptr(config_store), refresh_playlist_hint]() {
        if (auto store = store_weak.lock()) keys->set_keymap(store->config().keybinds);
        if (auto s = settings_weak.lock()) s->on_keymap_changed();
        refresh_playlist_hint();
    };
    main_window->on_refresh_library_clicked([library
#if MPVX_HAS_PLUGINS
                                             , plugins
#endif
    ]() {
        library->request_refresh();
#if MPVX_HAS_PLUGINS
        if (plugins) plugins->sync(/*asked=*/true);
#endif
    });

    mpvx::app::apply_preferences(*main_window, cfg);
    mpvx::app::apply_session_defaults(*main_window, cfg);
    mpvx::app::apply_state(*main_window, cfg, initial_state);
    // Touch mode: on a phone the sidebar covers most of the library, so it starts closed.
    if (ports.touch_mode) main_window->set_sidebar_open(false);
    settings->show_startup_problems();
    if (library->history_load_failed()) {
        settings->show_notice("Watch history could not be read; preserving existing file without overwriting.");
    }
    if (const auto broken = playlist_store->broken_files(); !broken.empty()) {
        // Quarantined as .broken, never deleted (§5.2).
        settings->show_notice(broken.size() == 1 ? std::format("Couldn't read playlist {}; it was kept as .broken.", broken.front())
                                                 : std::format("Couldn't read {} playlist files; they were kept as .broken.", broken.size()));
    }

    // Render tier (§3.2): chrome stays solid until the first frame confirms the renderer.
    std::function<void()> on_first_frame = [] {};
#if MPVX_HAS_PLUGINS
    on_first_frame = [plugins]() {
        if (plugins) plugins->app_ready();
    };
#endif
    if (renderer_boot) {
        renderer_boot->persist = [library, state_path, initial_state](const mpvx::RendererState& r) {
            mpvx::State st = initial_state;
            st.renderer = r;
            library->write_file(state_path, mpvx::serialize_state(st));
        };
        renderer_boot->attach(*main_window, [ui_weak, on_first_frame](mpvx::app::RenderTier tier, std::string label, bool demoted) {
            on_first_frame();
            auto ui = ui_weak.lock();
            if (!ui) return;
            (*ui)->global<Theme>().set_render_tier(static_cast<int>(tier));
            (*ui)->set_about_renderer(slint::SharedString(label));
            (*ui)->set_about_renderer_demoted(demoted);
        });
    } else {
        // Fixed GPU backend (Android: Skia on OpenGL ES).
        main_window->global<Theme>().set_render_tier(static_cast<int>(mpvx::app::RenderTier::Gpu));
        main_window->set_about_renderer(slint::SharedString(ports.renderer_label));
        slint::Timer::single_shot(std::chrono::milliseconds(0), on_first_frame);
    }
    {
        // Missing library roots show the picker's empty state plus a Settings link (§10).
        main_window->set_library_root_missing(library->all_roots_missing());
    }


    // Mini player state machine; also owns render-target sizing (largest video-aspect
    // rectangle in physical pixels, so mpv never paints letterbox bars). GUI-thread only.
    auto mini = std::make_shared<MiniPlayerController>(ui_weak, player, renderer, library, active_media_path);
    mini->set_fps_cap(cfg.mini.fps_cap == mpvx::FpsCap::Fps30);


    // Helper to refresh normalized A/B markers on the UI thread
    auto refresh_ab_markers = [ui_weak, player]() {
        auto state = player->ab_loop_state();
        auto a = player->ab_loop_a();
        auto b = player->ab_loop_b();
        double dur = player->duration();

        float a_norm = (a.has_value() && dur > 0.0) ? static_cast<float>(std::clamp(*a / dur, 0.0, 1.0))
                     : a.has_value() ? 0.0f : -1.0f;
        float b_norm = (b.has_value() && dur > 0.0) ? static_cast<float>(std::clamp(*b / dur, 0.0, 1.0))
                     : b.has_value() ? 1.0f : -1.0f;

        slint::invoke_from_event_loop([ui_weak, state, a_norm, b_norm]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_ab_loop_state(mpvx::enum_cast<::AbLoopState>(state));
                ui->set_ab_loop_a_norm(a_norm);
                ui->set_ab_loop_b_norm(b_norm);
            }
        });
    };

    // Helper to refresh normalized chapter ticks and active chapter flag on the UI thread
    auto refresh_chapters = [ui_weak, player]() {
        auto chapters = player->chapters();
        double dur = player->duration();
        int active_chapter = player->current_chapter();

        slint::invoke_from_event_loop([ui_weak, chapters, dur, active_chapter]() {
            auto ui_opt = ui_weak.lock();
            if (!ui_opt) return;
            auto ui = *ui_opt;

            std::vector<ChapterItem> items;
            items.reserve(chapters.size());
            for (const auto& ch : chapters) {
                float norm = (dur > 0.0) ? static_cast<float>(std::clamp(ch.time / dur, 0.0, 1.0)) : 0.0f;
                items.push_back(ChapterItem{
                    ch.index,
                    slint::SharedString(ch.title),
                    slint::SharedString(mpvx::format_timestamp(ch.time)),
                    norm,
                    ch.index == active_chapter
                });
            }
            ui->set_chapters(std::make_shared<slint::VectorModel<ChapterItem>>(std::move(items)));
        });
    };

    // Playback progress coordinator (watch-history spec §4.1, §5.6, §5.7, §6.4):
    // - Uses atomic Player::progress_snapshot() (zero cross-file TOCTOU, zero hot-path syscalls)
    // - Tracks clear_epoch_at_last_advance so clearing history while paused never re-inserts on shutdown
    // - Coalesces 60 Hz on_time_pos ticks to >= 1.0 s / load_gen / threshold crossings
    struct ProgressTracker {
        std::mutex mu;
        uint64_t clear_epoch_at_last_advance{0};
        uint64_t last_observed_gen{0};
        double last_observed_pos{0.0};
        uint64_t last_recorded_gen{0};
        double last_recorded_pos{-1.0};
    };
    auto progress_tracker = std::make_shared<ProgressTracker>();
    progress_tracker->clear_epoch_at_last_advance = library->history_clear_epoch();

    auto flush_progress_and_frame = [player, renderer, library, progress_tracker](bool capture_frame) {
        const auto snap = player->progress_snapshot();
        if (!snap.can_record || snap.duration_sec <= 0.0 ||
            !std::isfinite(snap.duration_sec) || !std::isfinite(snap.position_sec)) {
            return;
        }
        {
            std::lock_guard lock(progress_tracker->mu);
            if (progress_tracker->clear_epoch_at_last_advance != library->history_clear_epoch()) {
                return;
            }
            progress_tracker->last_recorded_gen = snap.load_gen;
            progress_tracker->last_recorded_pos = snap.position_sec;
        }
        library->record_playback_progress(
            snap.canonical_key, snap.position_sec, snap.duration_sec,
            /*force_flush=*/true, /*key_is_canonical=*/true);
        if (capture_frame) {
            const auto whc = library->watch_history_config();
            if (whc.capture_playback_frames && whc.record_watch_history &&
                mpvx::is_watch_position_past_start(snap.position_sec, snap.duration_sec, whc.policy) &&
                !mpvx::is_watch_position_completed(snap.position_sec, snap.duration_sec, whc.policy)) {
                if (auto frame = renderer->latest_frame()) {
                    library->save_playback_frame(snap.path, std::move(*frame));
                }
            }
        }
    };
    mini->set_flush_callback(flush_progress_and_frame);

    mpvx::PlayerCallbacks callbacks;
    // Playback state for the platform (keep-screen-on, audio focus, PiP actions): reported on
    // change only.
    auto playing_reported = std::make_shared<std::optional<bool>>();
    auto report_playing = [playing_reported, hook = ports.playing_changed](bool playing) {
        if (!hook || *playing_reported == playing) return;
        *playing_reported = playing;
        hook(playing);
    };
    // The play/pause button and the platform show what was asked for (Player::wants_playing),
    // not mpv's last report: a tap shows at once, a file that is opening shows as playing, and a
    // second tap or a notification action can't act on a stale state. GUI thread.
    auto publish_playing = [ui_weak, player, report_playing]() {
        MPVX_ASSERT_GUI_THREAD();
        const bool playing = player->wants_playing();
        if (auto ui = ui_weak.lock()) (*ui)->set_is_playing(playing);
        report_playing(playing);
    };
    callbacks.on_state_changed = [ui_weak, player, renderer, mini, end_hud, flush_progress_and_frame,
                                  publish_playing](mpvx::PlaybackState state) {
        if (state == mpvx::PlaybackState::Paused) {
            flush_progress_and_frame(true);
        }
        if (state == mpvx::PlaybackState::Idle) {
            // Playback ended without an explicit stop (e.g. error): keep libmpv's clear frame
            // and any resize redraws away from the UI until the next video is configured.
            renderer->suspend_output();
        }
        slint::invoke_from_event_loop([ui_weak, player, mini, end_hud, publish_playing]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                const auto latest = player->state();
                publish_playing();
                // Playing again (replay, Space in the tile) leaves the end (§4.3).
                if (latest == mpvx::PlaybackState::Playing && end_hud->ended()) end_hud->reset();
                if (latest == mpvx::PlaybackState::Idle) {
                    ui->set_has_video(false);
                    ui->set_is_buffering(false);
                }
                mini->on_playback_state(latest);
            }
        });
    };

    callbacks.on_buffering_changed = [ui_weak](bool buffering) {
        slint::invoke_from_event_loop([ui_weak, buffering]() {
            if (auto ui_opt = ui_weak.lock()) {
                (*ui_opt)->set_is_buffering(buffering);
            }
        });
    };

    callbacks.on_time_pos = [ui_weak, player, library, progress_tracker](double pos) {
        const auto snap = player->progress_snapshot();
        if (snap.can_record && snap.duration_sec > 0.0 &&
            std::isfinite(snap.duration_sec) && std::isfinite(snap.position_sec)) {
            const auto whc = library->watch_history_config();
            bool should_record = false;
            {
                std::lock_guard lock(progress_tracker->mu);
                const bool playing = !player->is_paused();
                if (snap.load_gen != progress_tracker->last_observed_gen) {
                    progress_tracker->last_observed_gen = snap.load_gen;
                    progress_tracker->last_observed_pos = snap.position_sec;
                    if (playing) {
                        progress_tracker->clear_epoch_at_last_advance = library->history_clear_epoch();
                    }
                } else if (playing && std::abs(snap.position_sec - progress_tracker->last_observed_pos) >= 0.25) {
                    progress_tracker->last_observed_pos = snap.position_sec;
                    progress_tracker->clear_epoch_at_last_advance = library->history_clear_epoch();
                }

                if (progress_tracker->clear_epoch_at_last_advance == library->history_clear_epoch()) {
                    const bool gen_changed = (snap.load_gen != progress_tracker->last_recorded_gen);
                    const bool delta_met = (std::abs(snap.position_sec - progress_tracker->last_recorded_pos) >= 1.0);
                    const bool crossed_start = !gen_changed &&
                        (mpvx::is_watch_position_past_start(progress_tracker->last_recorded_pos, snap.duration_sec, whc.policy) !=
                         mpvx::is_watch_position_past_start(snap.position_sec, snap.duration_sec, whc.policy));
                    const bool crossed_end = !gen_changed &&
                        (mpvx::is_watch_position_completed(progress_tracker->last_recorded_pos, snap.duration_sec, whc.policy) !=
                         mpvx::is_watch_position_completed(snap.position_sec, snap.duration_sec, whc.policy));
                    if (gen_changed || delta_met || crossed_start || crossed_end) {
                        progress_tracker->last_recorded_gen = snap.load_gen;
                        progress_tracker->last_recorded_pos = snap.position_sec;
                        should_record = true;
                    }
                }
            }
            if (should_record) {
                library->record_playback_progress(
                    snap.canonical_key, snap.position_sec, snap.duration_sec,
                    /*force_flush=*/false, /*key_is_canonical=*/true);
            }
        }
        const double dur = player->duration();
        float progress = dur > 0.0 ? static_cast<float>(std::clamp(pos / dur, 0.0, 1.0)) : 0.0f;
        std::string time_str = mpvx::format_time_readout(pos, dur);

        slint::invoke_from_event_loop([ui_weak, progress, time_str]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_progress(progress);
                ui->set_time_text(slint::SharedString(time_str));
            }
        });
    };

    callbacks.on_duration = [ui_weak, player, refresh_ab_markers, refresh_chapters](double dur) {
        double pos = player->time_pos();
        std::string time_str = mpvx::format_time_readout(pos, dur);

        slint::invoke_from_event_loop([ui_weak, time_str]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_time_text(slint::SharedString(time_str));
            }
        });
        refresh_ab_markers();
        refresh_chapters();
    };

    callbacks.on_media_title = [ui_weak, notify = ports.media_title_changed](const std::string& title) {
        slint::invoke_from_event_loop([ui_weak, title, notify]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_media_title(slint::SharedString(title));
            }
            if (notify) notify(title);
        });
    };

    callbacks.on_volume = [ui_weak](double vol) {
        slint::invoke_from_event_loop([ui_weak, vol]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_volume(static_cast<float>(vol));
            }
        });
    };

    callbacks.on_mute = [ui_weak](bool muted) {
        slint::invoke_from_event_loop([ui_weak, muted]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_is_muted(muted);
            }
        });
    };

    // Subtitles next to a video that isn't a local file.
    std::function<void()> load_remote_subtitles = []() {};
#if MPVX_HAS_CLOUD
    // Google Drive (docs/google-drive-spec.md §5.8).
    load_remote_subtitles = [cloud, player, active_media_path, config_store]() {
        slint::invoke_from_event_loop([cloud, player, active_media_path, config_store]() {
            const std::string path = *active_media_path;
            if (!path.starts_with("gdrive://") || config_store->config().subtitles.auto_load == mpvx::SubAuto::No) return;
            cloud->find_sidecar_subtitles(path, [player](mpvx::cloud::Result<std::vector<std::string>> r) {
                if (!r) return;
                for (const auto& uri : *r) (void)player->add_subtitle_file(uri, /*select=*/false);
            });
        });
    };
#endif
#if MPVX_HAS_PLUGINS
    if (plugins) {
        load_remote_subtitles = [plugins, active_media_path, player_weak = std::weak_ptr(player), others = load_remote_subtitles]() {
            others();
            slint::invoke_from_event_loop([plugins, active_media_path, player_weak]() {
                plugins->sources().load_subtitles(*active_media_path, player_weak, [active_media_path]() { return *active_media_path; });
            });
        };
    }
#endif
    // Tells the user why the current file can't be played: `msg`, unless Drive or the plugin knows
    // the precise reason (§5.6). GUI thread.
    const auto explain_error = [settings_weak, active_media_path
#if MPVX_HAS_CLOUD
                                , cloud
#endif
#if MPVX_HAS_PLUGINS
                                , plugins
#endif
    ](std::string msg) {
#if MPVX_HAS_CLOUD
        const std::string path = *active_media_path;
        if (path.starts_with("gdrive://")) {
            if (auto e = cloud->last_stream_error(path)) {
                msg = e->message;
                if (e->code == mpvx::cloud::ErrorCode::AbusiveFile) {
                    if (auto u = mpvx::parse_cloud_uri(path)) cloud->acknowledge_abuse(u->id);
                    msg += " Open it again to play it anyway.";
                }
            }
        }
#endif
        bool explained = false;
#if MPVX_HAS_PLUGINS
        explained = plugins && plugins->sources().explain_error(*active_media_path);
#endif
        if (auto s = settings_weak.lock(); s && !explained) s->show_notice(msg);
    };
    // A failed open (mpv END_FILE with an error).
    callbacks.on_error = [explain_error, ui_weak, player, mini, publish_playing](const std::string& err) {
        slint::invoke_from_event_loop([=]() {
            explain_error(std::format("Couldn't open this file ({}).", err));
            publish_playing();
            // Nothing left to watch: back to the library instead of a blank player (the toast
            // says why). A file started since then is opening, so it stays put.
            if (auto ui = ui_weak.lock(); ui && (*ui)->get_view_mode() == AppViewMode::Player &&
                                          !player->is_file_loaded() && !player->is_opening()) {
                mini->enter_picker();
            }
        });
    };

    callbacks.on_file_loaded = [ui_weak, renderer, load_remote_subtitles](const std::string& /*file*/) {
        load_remote_subtitles();
        // Loading a file ends the previous one (END_FILE -> Idle -> suspend_output()), so
        // frame delivery must resume for every newly loaded file. video-out-params alone is
        // not enough: mpv deduplicates property changes, so a next file with the same
        // display size may produce no video-size event at all and output would stay
        // suspended (stuck last frame, "mpv_render_context_render() not being called").
        // FILE_LOADED fires after the old file's clear frame and never on stop, and before
        // the new file's first frame, so anything rendered while suspended is that clear
        // frame: drop it instead of re-rendering it (a black flash before the new file).
        renderer->resume_output(mpvx::app::VideoOutput::ResumeFrom::NextFrame);
        slint::invoke_from_event_loop([ui_weak]() {
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_has_video(true);
            }
        });
    };

    callbacks.on_tracks_changed = [ui_weak, mini](const std::vector<mpvx::MediaTrack>& tracks) {
        slint::invoke_from_event_loop([ui_weak, mini, tracks]() {
            auto ui_opt = ui_weak.lock();
            if (!ui_opt) return;
            auto ui = *ui_opt;
            mini->on_tracks(tracks);

            std::vector<TrackItem> sub_items;
            std::vector<TrackItem> audio_items;
            bool subs_enabled = false;
            int active_sub_idx = -1;

            for (const auto& t : tracks) {
                TrackItem item{
                    t.id,
                    slint::SharedString(t.display_label()),
                    slint::SharedString(t.lang),
                    slint::SharedString(t.codec),
                    t.selected
                };
                if (t.type == "sub") {
                    if (t.selected) {
                        subs_enabled = true;
                        active_sub_idx = static_cast<int>(sub_items.size());
                    }
                    sub_items.push_back(std::move(item));
                } else if (t.type == "audio") {
                    audio_items.push_back(std::move(item));
                }
            }

            ui->set_subtitle_tracks(std::make_shared<slint::VectorModel<TrackItem>>(std::move(sub_items)));
            ui->set_audio_tracks(std::make_shared<slint::VectorModel<TrackItem>>(std::move(audio_items)));
            ui->set_has_subtitles_enabled(subs_enabled);
            ui->set_active_subtitle_index(active_sub_idx);
        });
    };

    callbacks.on_chapters_changed = [refresh_chapters](const std::vector<mpvx::Chapter>&) {
        refresh_chapters();
    };

    callbacks.on_chapter_changed = [refresh_chapters](int) {
        refresh_chapters();
    };

    callbacks.on_ab_loop_changed = [refresh_ab_markers](mpvx::AbLoopState, std::optional<double>, std::optional<double>) {
        refresh_ab_markers();
    };

    callbacks.on_loop_mode_changed = [ui_weak, sync_queue_ui](mpvx::LoopMode mode) {
        slint::invoke_from_event_loop([ui_weak, mode, sync_queue_ui]() {
            if (auto ui_opt = ui_weak.lock()) {
                (*ui_opt)->set_loop_mode(mpvx::enum_cast<::LoopMode>(mode));
            }
            (*sync_queue_ui)();  // Loop queue changes whether Next wraps (§3.5)
        });
    };

    // Whether the download of this remote file broke off. Any thread.
    const auto stream_broke = [
#if MPVX_HAS_CLOUD
                                  cloud
#endif
#if MPVX_HAS_CLOUD && MPVX_HAS_PLUGINS
                                  ,
#endif
#if MPVX_HAS_PLUGINS
                                  plugins
#endif
    ]([[maybe_unused]] const std::string& path) {
        bool broke = false;
#if MPVX_HAS_CLOUD
        broke = path.starts_with("gdrive://") && cloud->last_stream_error(path).has_value();
#endif
#if MPVX_HAS_PLUGINS
        broke = broke || (plugins && plugins->stream_broke(path));
#endif
        return broke;
    };
    // End of the current file (§3.3, watch-history spec §3.3, §4.3, §6.5). Authoritative EOF
    // completion runs before EndHudController::on_eof() so autoplay delay==0 never races it.
    callbacks.on_eof_reached = [ui_weak, player, library, end_hud, stream_broke, explain_error]() {
        const auto snap = player->progress_snapshot();
        // To mpv, a remote file that can't be read any further has ended. It hasn't been watched to its end, and
        // nothing else starts: the position was saved when mpv paused.
        if (stream_broke(snap.path)) {
            slint::invoke_from_event_loop([explain_error]() { explain_error("The connection to this video was lost."); });
            return;
        }
        if (snap.can_record) {
            library->record_playback_completed(snap.path, snap.duration_sec, snap.canonical_key);
        }
        slint::invoke_from_event_loop([ui_weak, player, library, end_hud]() {
            if (auto ui_opt = ui_weak.lock(); ui_opt && (*ui_opt)->get_view_mode() == AppViewMode::Picker) {
                library->request_refresh();
            }
            if (!player->is_file_loaded() || player->is_opening()) return;
            end_hud->on_eof();
        });
    };

    callbacks.on_speed_changed = [ui_weak](double speed) {
        slint::invoke_from_event_loop([ui_weak, speed]() {
            if (auto ui_opt = ui_weak.lock()) {
                (*ui_opt)->set_playback_speed(static_cast<float>(speed));
            }
        });
    };

    callbacks.on_video_size = [renderer, mini, aspect_hook = ports.video_aspect_changed](mpvx::VideoDisplaySize size) {
        if (size.valid()) {
            renderer->resume_output(); // video (re)configured, e.g. after a track change
        }
        slint::invoke_from_event_loop([mini, size, aspect_hook]() {
            mini->set_video_size(size);
            if (aspect_hook) aspect_hook(size.valid() ? size.aspect() : 0.0);
        });
    };
    // Touch gestures (spec §8.3). Long press: 2x speed while held, then the previous speed.
    auto held_speed = std::make_shared<std::optional<double>>();
    main_window->on_speed_hold([player, held_speed](bool on) {
        if (on && !*held_speed) {
            *held_speed = player->speed();
            (void)player->set_speed(2.0);
        } else if (!on && *held_speed) {
            (void)player->set_speed(**held_speed);
            held_speed->reset();
        }
    });
    main_window->on_video_zoom_changed([player](float zoom) {
        (void)player->set_property_async("video-zoom", std::format("{:.3f}", zoom));
    });
    main_window->on_brightness_delta([hook = ports.adjust_brightness](float delta) {
        if (hook) hook(delta);
    });
    // Background audio (spec §5.4): the setting, or the headphones button while it is off.
    {
        const bool background_audio = config_store->config().playback.background_audio;
        main_window->set_background_audio_button(ports.play_audio_in_background && !background_audio);
        if (ports.background_audio_changed) ports.background_audio_changed(background_audio);
        main_window->on_background_audio_clicked([player, publish_playing, hook = ports.play_audio_in_background]() {
            if (!hook) return;
            // "Play just the audio": a paused video starts playing as it goes to the background.
            if (!player->wants_playing() && (player->is_file_loaded() || player->is_opening())) {
                (void)player->play();
                publish_playing();
            }
            hook();
        });
    }
    main_window->on_view_mode_changed([hook = ports.player_view_changed
#if MPVX_HAS_PLUGINS
                                       , plugins
#endif
    ](AppViewMode mode) {
        if (hook) hook(mode == AppViewMode::Player);
#if MPVX_HAS_PLUGINS
        if (plugins && mode == AppViewMode::Picker) plugins->sync(/*asked=*/false);
#endif
    });

    player->set_callbacks(std::move(callbacks));

    // --- Bind UI Callbacks -> Player & Window Actions ---
    main_window->on_play_pause_clicked([player, ui_weak, publish_playing]() {
        // Nothing loaded or opening: Play asks what to open. A file that is still opening (state
        // Idle until it loads) pauses and resumes like a loaded one.
        if (!player->is_file_loaded() && !player->is_opening()) {
            if (auto ui_opt = ui_weak.lock()) {
                (*ui_opt)->set_active_popover(ActivePopover::OpenUrlModal);
            }
            return;
        }
        (void)player->toggle_pause();
        publish_playing();
    });

    main_window->on_stop_clicked([player, renderer, library, ui_weak, flush_progress_and_frame]() {
        // Flush progress and capture the last rendered frame before suspend_output()/stop() clear them.
        flush_progress_and_frame(true);
        // Suspend before stopping: libmpv renders a black clear frame right after `stop`,
        // which would otherwise set has-video back to true.
        renderer->suspend_output();
        (void)player->stop();
        if (auto ui_opt = ui_weak.lock()) {
            auto ui = *ui_opt;
            ui->set_is_playing(false);
            ui->set_has_video(false);
            ui->set_is_buffering(false);
            ui->set_progress(0.0f);
            ui->set_time_text(slint::SharedString("0:00 | 0:00"));
            ui->set_media_title(slint::SharedString(""));
            if (ui->get_view_mode() == AppViewMode::Picker) {
                library->request_refresh();
            }
        }
    });

    main_window->on_seek_requested([player, ui_weak, end_hud](float fraction) {
        end_hud->reset();  // seeking leaves the end (§4.3)
        double dur = player->duration();
        if (dur > 0.0) {
            float clamped = std::clamp(fraction, 0.0f, 1.0f);
            double target = static_cast<double>(clamped) * dur;
            if (auto ui_opt = ui_weak.lock()) {
                auto ui = *ui_opt;
                ui->set_is_buffering(true);
                ui->set_progress(clamped);
                ui->set_time_text(slint::SharedString(mpvx::format_time_readout(target, dur)));
            }
            (void)player->seek(target, true);
        }
    });

    main_window->on_relative_seek_requested([player, end_hud](float delta_secs) {
        end_hud->reset();
        (void)player->seek_relative(static_cast<double>(delta_secs));
    });

    main_window->on_volume_changed([player](float vol) {
        (void)player->set_volume(static_cast<double>(vol));
    });

    main_window->on_mute_toggled([player]() {
        (void)player->set_mute(!player->is_muted());
    });

    main_window->on_ab_loop_cycled([player]() {
        (void)player->cycle_ab_loop();
    });

    main_window->on_ab_loop_cleared([player]() {
        (void)player->clear_ab_loop();
    });

    main_window->on_loop_mode_cycled([player]() {
        mpvx::LoopMode next = mpvx::LoopMode::Off;
        switch (player->loop_mode()) {
            case mpvx::LoopMode::Off:
                next = mpvx::LoopMode::File;
                break;
            case mpvx::LoopMode::File:
                next = mpvx::LoopMode::Playlist;
                break;
            case mpvx::LoopMode::Playlist:
                next = mpvx::LoopMode::Off;
                break;
        }
        (void)player->set_loop_mode(next);
    });

    main_window->on_subtitle_track_selected([player](int sid) {
        (void)player->set_subtitle_track(sid);
    });

    main_window->on_load_external_subtitle_clicked([player, library, active_media_path, settings_weak, no_picker_hint]() {
        // Subtitles usually sit next to the video, so start the picker in its folder.
        mpvx::DialogRequest request{
            .title = "Select External Subtitle File",
            .directory = false,
            .start_dir = mpvx::picker_start_dir_for(*active_media_path),
            .filters = mpvx::subtitle_file_filters(),
        };
        library->open_media_file_dialog(std::move(request), [player, settings_weak, no_picker_hint](mpvx::DialogResult result) {
                if (result.status == mpvx::DialogStatus::Unavailable) {
                    show_no_picker_toast(settings_weak, no_picker_hint);
                    return;
                }
                if (result.status != mpvx::DialogStatus::Selected) {
                    return;
                }
                slint::invoke_from_event_loop([player, path = std::move(result.path)]() {
                    (void)player->add_subtitle_file(path);
                });
            });
    });

    main_window->on_audio_track_selected([player](int aid) {
        (void)player->set_audio_track(aid);
    });

    main_window->on_chapter_selected([player](int index) {
        (void)player->set_chapter(index);
    });

    main_window->on_speed_changed([player](float speed) {
        (void)player->set_speed(static_cast<double>(speed));
    });

    main_window->on_hwdec_changed([player](slint::SharedString mode) {
        (void)player->set_hwdec(std::string_view(mode));
    });

    main_window->on_aspect_changed([player](slint::SharedString aspect) {
        (void)player->set_aspect_override(std::string_view(aspect));
    });

    // Every "play this" entry point goes through here (GUI thread). Opening can take seconds
    // (Drive, URLs), so the HUD is reset first: nothing of the previous file (title, time,
    // progress) is shown or saved while the new one opens. `resume` continues an in-progress
    // history entry when the Resume setting allows it.
    //
    // Watch queue (docs/playlists-queue-spec.md §3.1, §7.4): `queue` replaces the queue (a
    // provisional queue of one is completed by the library, §3.1.1); without it the queue is
    // kept (Next/Previous/Autoplay). `keep_surface` keeps the mini tile a tile (§3.7, R2).
    struct StartOptions {
        bool resume = true;
        std::optional<mpvx::app::QueueRequest> queue;
        bool keep_surface = false;
    };
    auto start_playback = [player, library, ui_weak, mini, active_media_path, config_store, picker_ui, queue,
                           sync_queue_ui, end_hud, flush_progress_and_frame, publish_playing](const std::string& target, StartOptions opts) {
        MPVX_ASSERT_GUI_THREAD();
        if (target.empty()) return;

        // Clicking the video already playing in the Mini Player expands it instead of reloading
        // and re-buffering (watch-history spec §4.5, G6).
        const auto cur_snap = player->progress_snapshot();
        const std::string target_key = mpvx::history_key_for(target);
        if (!opts.keep_surface && (player->is_file_loaded() || player->is_opening()) &&
            !target_key.empty() && target_key == cur_snap.canonical_key) {
            if (opts.resume) {
                mini->expand();
                (void)player->play();
            } else {
                mini->expand();
                end_hud->reset();
                (void)player->seek(0.0, true);
                (void)player->play();
            }
            publish_playing();
            return;
        }

        end_hud->reset();
        if (opts.queue) {
            auto& req = *opts.queue;
            const bool provisional = req.resolve.has_value();
            const uint64_t gen = queue->replace(req.source, std::move(req.items), req.start, provisional);
            if (provisional) {
                library->resolve_queue(std::move(*req.resolve), [queue, sync_queue_ui, gen](mpvx::QueueResolution r) {
                    slint::invoke_from_event_loop([queue, sync_queue_ui, gen, r = std::move(r)]() mutable {
                        std::optional<mpvx::QueueSource> src;
                        if (queue->source().name.empty()) src = mpvx::QueueSource{queue->source().kind, r.folder, r.folder_name};
                        if (queue->resolve(gen, std::move(r.items), std::move(src))) (*sync_queue_ui)();
                    });
                });
            }
        }
        if (!opts.keep_surface) mini->leave_for_load(); // from the tile, the morph starts at the tile (§3.3)
        flush_progress_and_frame(true);
        if (opts.keep_surface) {
            if (!target_key.empty() && target_key != cur_snap.canonical_key) {
                picker_ui->unpin_hero();
            }
            if (auto ui_opt = ui_weak.lock(); ui_opt && (*ui_opt)->get_view_mode() == AppViewMode::Picker) {
                library->request_refresh();
            }
        }
        *active_media_path = target;

        player->clear_pending_resume();
        const auto& pcfg = config_store->config().playback;
        if (opts.resume && pcfg.resume) {
            const auto whc = library->watch_history_config();
            if (auto entry = library->get_watch_entry(target); entry.has_value() && entry->is_in_progress(whc.policy)) {
                const double resume_sec = entry->effective_resume_position(
                    static_cast<double>(pcfg.resume_rewind_s), whc.policy);
                if (resume_sec > 0.0) {
                    std::println(stderr, "[mpvx] resuming at {:.1f} s", resume_sec);
                    player->set_pending_resume(resume_sec);
                }
            }
        }

        // Shown until mpv reports media-title: the library's title when the video is on screen,
        // the queue's title for a queue move, else the file name. A remote URI only holds an id,
        // so it waits for the real name.
        std::string title;
        if (auto t = picker_ui->title_for_path(target)) {
            title = std::move(*t);
        } else if (const auto* cur = queue->current(); cur && cur->path == target && !cur->title.empty()) {
            title = cur->title;
        } else if (mpvx::is_remote_uri(target)) {
            title.clear();
        } else if (target.find("://") != std::string::npos) {
            title = target;
        } else {
            title = mpvx::normalize_video_title(std::filesystem::path(target).filename().string());
        }

        std::println("[mpvx] Loading media: {}", target);
        if (auto ui_opt = ui_weak.lock()) {
            auto ui = *ui_opt;
            if (std::abs(ui->get_video_zoom()) > 0.0f) {
                // A pinch zoom (spec §8.3) belongs to the video it was made on.
                ui->set_video_zoom(0.0f);
                (void)player->set_property_async("video-zoom", "0");
            }
            ui->set_media_title(slint::SharedString(title));
            ui->set_progress(0.0f);
            ui->set_time_text(slint::SharedString(mpvx::format_time_readout(0.0, 0.0)));
            if (!opts.keep_surface) {
                ui->set_view_mode(AppViewMode::Player);
                ui->set_hud_visible(true);
                ui->set_pointer_idle_ms(0);
            }
        }
        (void)player->load_file(target);
        (void)player->play();
        publish_playing();
        (*sync_queue_ui)();
    };

    // Next / Previous through the queue (§3.2). A URL mpv expanded itself keeps mpv's playlist
    // (§3.6). At the first entry Previous restarts the video; at the end Next does nothing
    // unless the queue loops (§3.5).
    *queue_step = [queue, player, queue_wraps, start_playback, end_hud](int dir) {
        MPVX_ASSERT_GUI_THREAD();
        if (player->playlist_count() > 1) {
            (void)(dir > 0 ? player->playlist_next() : player->playlist_prev());
            return;
        }
        const mpvx::QueueItem* item = dir > 0 ? queue->advance(queue_wraps()) : queue->back();
        if (item == nullptr) {
            if (dir < 0 && player->is_file_loaded()) {
                end_hud->reset();
                (void)player->seek(0.0, true);
            }
            return;
        }
        const std::string target = item->path;  // start_playback must not see the queue move under it
        start_playback(target, StartOptions{.resume = true, .queue = std::nullopt, .keep_surface = true});
    };
    main_window->on_prev_clicked([queue_step]() { (*queue_step)(-1); });
    main_window->on_next_clicked([queue_step]() { (*queue_step)(+1); });

    // End-of-video HUD actions (§4.3).
    main_window->on_end_hud_library([mini]() { mini->enter_picker(); });  // the video stays loaded
    main_window->on_end_hud_play_next([end_hud]() { end_hud->play_next_now(); });
    main_window->on_end_hud_replay([player, end_hud]() {
        end_hud->reset();
        (void)player->play();  // at the end, play() restarts from 0:00
    });
    main_window->on_autoplay_toggled([set_autoplay](bool on) { set_autoplay(on); });

    // Up Next: see, jump through and edit the queue (docs/playlists-queue-spec.md §3.9).
    *queue_ui = mpvx::app::QueueController::install(
        main_window, queue,
        mpvx::app::QueueController::Hooks{
            .play_entry =
                [start_playback](const std::string& path) {
                    start_playback(path, StartOptions{.resume = true, .queue = std::nullopt, .keep_surface = true});
                },
            .play_new =
                [start_playback, picker_ui](const std::string& path, const std::string& section) {
                    start_playback(path, StartOptions{.resume = true, .queue = picker_ui->queue_for_click(section, path)});
                },
            .title_for =
                [picker_ui](std::string_view path) {
                    if (auto info = picker_ui->video_info(path)) return info->title;
                    return mpvx::normalize_video_title(std::filesystem::path(path).filename().string());
                },
            .notice =
                [settings_weak](std::string text) {
                    if (auto s = settings_weak.lock()) s->show_notice(std::move(text));
                },
            .queue_edited = [sync_queue_ui]() { (*sync_queue_ui)(); },
            .loop_on = queue_wraps,
        });

    // Playlists (docs/playlists-queue-spec.md §5): popover, Quick add, sidebar, playlist views.
    *playlists_ui = mpvx::app::PlaylistController::install(
        main_window, playlist_store,
        mpvx::app::PlaylistController::Hooks{
            .describe =
                [active_media_path, picker_ui, queue, player, ui_weak](std::string_view path_in)
                    -> std::optional<mpvx::app::VideoRef> {
                    const std::string path = path_in.empty() ? *active_media_path : std::string(path_in);
                    if (path.empty()) return std::nullopt;
                    mpvx::app::VideoRef v;
                    v.path = path;
                    v.key = mpvx::LibraryService::history_key_for(path);
                    if (auto info = picker_ui->video_info(path)) {
                        v.title = info->title;
                        v.duration_sec = info->duration_sec;
                        if (info->size != static_cast<uint64_t>(-1)) v.size = info->size;
                    }
                    const auto* cur = queue->current();
                    const bool is_current = cur && cur->path == path;
                    if (v.title.empty() && is_current) v.title = cur->title;
                    const bool playing = path == *active_media_path;
                    if (v.title.empty() && playing) {
                        if (auto ui = ui_weak.lock()) v.title = std::string((*ui)->get_media_title());
                    }
                    if (playing && v.duration_sec <= 0.0 && player->is_file_loaded()) v.duration_sec = player->duration();
                    const bool local = !path.empty() && path.front() == '/';
                    if (v.title.empty()) {
                        v.title = local ? mpvx::normalize_video_title(std::filesystem::path(path).filename().string()) : path;
                    }
                    if (local) {
                        v.folder_name = std::filesystem::path(path).parent_path().filename().string();
                        std::error_code ec;
                        if (v.size == 0) {
                            if (const auto sz = std::filesystem::file_size(path, ec); !ec) v.size = sz;
                        }
                    } else if (is_current && (queue->source().kind == mpvx::QueueSourceKind::Folder ||
                                              queue->source().kind == mpvx::QueueSourceKind::Shelf)) {
                        v.folder_name = queue->source().name;
                    }
                    return v;
                },
            .toast =
                [settings_weak](std::string text, std::string action, std::function<void()> fn) {
                    if (auto s = settings_weak.lock()) {
                        s->show_action_toast(std::move(text), std::move(action), std::move(fn),
                                             mpvx::app::PlaylistController::kUndoToast);
                    }
                },
            .notice =
                [settings_weak](std::string text) {
                    if (auto s = settings_weak.lock()) s->show_notice(std::move(text));
                },
            .queue_items = [queue]() { return std::vector<mpvx::QueueItem>(queue->items().begin(), queue->items().end()); },
            .queue_source = [queue]() { return queue->source(); },
            .key_for = [](std::string_view p) { return mpvx::LibraryService::history_key_for(p); },
            .show_playlist = [library](const std::string& id) { library->navigate(mpvx::LibraryNavKind::Playlist, id); },
            .go_home = [library]() { library->navigate(mpvx::LibraryNavKind::Home); },
            .play_view =
                [picker_ui, start_playback]() {
                    if (auto e = picker_ui->first_playable_entry()) {
                        start_playback(e->first,
                                       StartOptions{.resume = true, .queue = picker_ui->queue_for_click(e->second, e->first)});
                    }
                },
            .viewed_playlist = [picker_ui]() { return picker_ui->viewed_playlist(); },
            .refresh_view = [library]() { library->request_refresh(); },
        });
    playlist_store->set_on_changed([weak = std::weak_ptr(*playlists_ui)]() {
        if (auto c = weak.lock()) c->on_store_changed();
    });

    // Plays a gdrive:// file (transfers popover, Drive links).
    // Its folder follows it in the queue when the Drive index knows the folder (§3.1).
    *play_uri = [start_playback](const std::string& target) {
        start_playback(target, StartOptions{.resume = true, .queue = mpvx::app::sibling_queue(target, {})});
    };

    main_window->on_open_url_submitted([start_playback, cloud_controller, settings_weak
#if MPVX_HAS_PLUGINS
                                        , plugins
#endif
    ](slint::SharedString url) {
        std::string target(url);
        while (!target.empty() && (target.back() == ' ' || target.back() == '\n')) target.pop_back();
        while (!target.empty() && target.front() == ' ') target.erase(0, 1);
        if (target.empty()) return;
        // Drive share links resolve to gdrive:// through a connected account (§5.7).
        if (cloud_controller->open_drive_link(target, [settings_weak](std::string message) {
                if (auto s = settings_weak.lock()) s->show_notice(std::move(message));
            })) {
            return;
        }
        auto play = [start_playback, target]() {
            start_playback(target, StartOptions{.resume = true, .queue = mpvx::app::lone_queue(target, {})});
        };
#if MPVX_HAS_PLUGINS
        if (plugins) return plugins->open_link(target, std::move(play));
#endif
        play();
    });

    main_window->on_open_file_clicked([start_playback, library, ui_weak]() {
        mpvx::DialogRequest request{
            .title = "Open Media File", .directory = false, .start_dir = {}, .filters = mpvx::video_file_filters()};
        library->open_media_file_dialog(std::move(request), [start_playback, ui_weak](mpvx::DialogResult result) {
            if (result.status == mpvx::DialogStatus::Cancelled) {
                return;
            }
            if (result.status == mpvx::DialogStatus::Selected) {
                slint::invoke_from_event_loop([start_playback, path = std::move(result.path)]() {
                    // The file's folder becomes the queue, in natural name order (§3.1).
                    start_playback(path, StartOptions{.resume = true, .queue = mpvx::app::sibling_queue(path, {})});
                });
            } else {
                slint::invoke_from_event_loop([ui_weak]() {
                    if (auto ui_opt = ui_weak.lock()) {
                        (*ui_opt)->set_active_popover(ActivePopover::OpenUrlModal);
                    }
                });
            }
        });
    });

    // --- Video Picker Callbacks ---
    main_window->on_picker_nav_selected([library](PickerNavKind kind, slint::SharedString path) {
        library->navigate(mpvx::enum_cast<mpvx::LibraryNavKind>(kind), std::string(path));
    });

    main_window->on_picker_folder_toggled([library](slint::SharedString path) {
        library->toggle_folder_expanded(std::string(path));
    });

    main_window->on_picker_breadcrumb_clicked([library, picker_ui](int idx) {
        if (auto p = picker_ui->breadcrumb_path_at(idx)) {
            // Crumb 0 is always Home: the single root, or "Library" with several roots.
            if (idx == 0 || p->empty()) {
                library->navigate(mpvx::LibraryNavKind::Home);
            } else if (p->starts_with(mpvx::kPlaylistCrumbPrefix)) {
                library->navigate(mpvx::LibraryNavKind::Playlist, p->substr(mpvx::kPlaylistCrumbPrefix.size()));
            } else {
                library->navigate(mpvx::LibraryNavKind::Folder, std::move(*p));
            }
        }
    });

    main_window->on_picker_navigate_up([library]() {
        library->navigate_up();
    });

    main_window->on_picker_video_clicked([start_playback, picker_ui, settings_weak](slint::SharedString path, bool resume,
                                                                                    slint::SharedString section) {
        const std::string p(path);
        // An unavailable playlist entry explains itself instead of playing (§5.6).
        if (auto info = picker_ui->video_info(p); info && info->unavailable) {
            if (auto s = settings_weak.lock()) s->show_notice("Unavailable: " + info->unavailable_reason);
            return;
        }
        start_playback(p, StartOptions{.resume = resume, .queue = picker_ui->queue_for_click(std::string_view(section), p)});
    });

    main_window->on_picker_mark_watched([library, picker_ui](slint::SharedString path, bool watched) {
        picker_ui->unpin_hero_if_path(std::string_view(path));
        library->mark_watched(std::string_view(path), watched);
    });

    main_window->on_picker_reveal_in_file_manager([library](slint::SharedString path) {
        library->reveal_in_file_manager(std::string_view(path));
    });

    main_window->on_picker_request_thumbnail([library](slint::SharedString id_hex, slint::SharedString path) {
        library->request_thumbnail(std::string_view(id_hex), std::string_view(path));
    });

    main_window->on_picker_grid_columns_changed([picker_ui](int cols) {
        picker_ui->set_grid_columns(cols);
    });
    // Keyboard focus in the library (glass spec §11).
    main_window->on_picker_focus_move([picker_ui](int dir) { picker_ui->focus_move(dir); });
    main_window->on_picker_focus_activate([picker_ui]() { picker_ui->focus_activate(); });
    main_window->on_picker_focus_hero([picker_ui]() { picker_ui->focus_hero(); });
    main_window->on_picker_shelf_first_visible_changed([picker_ui](slint::SharedString key, int idx) {
        picker_ui->set_shelf_first_visible(std::string(key), idx);
    });
    main_window->on_picker_grid_rows_in_view_changed([picker_ui](int first, int last) {
        picker_ui->set_grid_rows_in_view(first, last);
    });
    main_window->on_picker_shelf_in_view_changed([picker_ui](int index, bool in_view) {
        picker_ui->set_shelf_in_view(index, in_view);
    });

    main_window->on_picker_search_changed([library, picker_ui](slint::SharedString query) {
        picker_ui->clear_focus();
        library->set_search_query(std::string(query));
    });

    main_window->on_picker_sort_changed([library, picker_ui](PickerSortMode mode) {
        picker_ui->clear_focus();
        library->set_sort_mode(mpvx::enum_cast<mpvx::LibrarySortMode>(mode));
    });

    main_window->on_picker_open_external_folder([library, settings_weak, no_picker_hint]() {
        library->open_external_folder_dialog([library, settings_weak, no_picker_hint](mpvx::DialogResult result) {
            if (result.status == mpvx::DialogStatus::Unavailable) {
                show_no_picker_toast(settings_weak, no_picker_hint);
                return;
            }
            if (result.status != mpvx::DialogStatus::Selected) return;
            slint::invoke_from_event_loop([library, dir = std::move(result.path)]() {
                library->navigate(mpvx::LibraryNavKind::Folder, dir);
            });
        });
    });

    // --- Mini Player (docs/mini-player-ui-spec.md) ---
    // Playback no longer pauses when the library opens; it continues in the mini player.
    main_window->on_return_to_picker_clicked([mini, picker_ui]() {
        picker_ui->start_home_visit();  // before enter_picker()'s refresh publishes
        mini->enter_picker();
    });
    main_window->on_return_to_player_clicked([mini]() { mini->expand(); });
    main_window->on_mini_expand_clicked([mini]() { mini->expand(); });
    main_window->on_mini_minimize_clicked([mini]() { mini->minimize(); });
    main_window->on_mini_restore_clicked([mini](bool resume) { mini->restore(resume); });
    main_window->on_mini_geometry_changed([mini]() { mini->on_mini_geometry_changed(); });
    main_window->on_mini_fps_cap_changed([mini](bool enabled) { mini->set_fps_cap(enabled); });

    // Frameless Window Management
    main_window->on_minimize_clicked([ui_weak]() {
        if (auto ui_opt = ui_weak.lock()) {
            (*ui_opt)->window().set_minimized(true);
        }
    });

    main_window->on_maximize_toggled([ui_weak]() {
        if (auto ui_opt = ui_weak.lock()) {
            auto ui = *ui_opt;
            bool next = !ui->window().is_maximized();
            ui->window().set_maximized(next);
            ui->set_is_maximized(next);
        }
    });

    main_window->on_fullscreen_toggled([ui_weak]() {
        if (auto ui_opt = ui_weak.lock()) {
            auto ui = *ui_opt;
            bool next = !ui->window().is_fullscreen();
            ui->window().set_fullscreen(next);
            ui->set_is_fullscreen(next);
        }
    });

    main_window->on_close_clicked([]() {
        slint::quit_event_loop();
    });

    main_window->on_window_drag_requested([ui_weak](float dx, float dy) {
        if (auto ui_opt = ui_weak.lock()) {
            auto& win = (*ui_opt)->window();
            if (win.is_maximized() || win.is_fullscreen()) return;
            float scale = win.scale_factor();
            auto pos = win.position();
            win.set_position(slint::PhysicalPosition({
                pos.x + static_cast<int>(std::lround(dx * scale)),
                pos.y + static_cast<int>(std::lround(dy * scale))
            }));
        }
    });

    // The Slint callback reports logical pixels; the controller reads the window's physical
    // size directly so HiDPI output is rendered at native resolution.
    main_window->on_viewport_resized([mini](int /*logical_w*/, int /*logical_h*/) {
        mini->on_window_resized();
    });

    // Opens a target handed over by the platform (CLI argument, VIEW/SEND intent). History is
    // keyed by absolute path (what the library scans), so `mpvx ./ep1.mkv` resumes and records
    // progress like a picker click does. Playback waits for the video output (GL: the first
    // render context, spec §5.3.4).
    auto open_external = [start_playback, renderer](std::string arg) {
        if (arg.empty()) return;
        if (arg.find("://") == std::string::npos) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(arg, ec)) {
                if (std::string canon = mpvx::canonicalize_local_path(arg); !canon.empty()) {
                    arg = std::move(canon);
                }
            }
        }
        renderer->when_ready([start_playback, arg = std::move(arg)]() {
            start_playback(arg, StartOptions{.resume = true, .queue = mpvx::app::sibling_queue(arg, {})});
        });
    };
#if MPVX_HAS_PLUGINS
    // What a plugin asks for takes the same way as the user's own click.
    if (plugins) {
        plugins->connect(
            main_window,
            {.actions =
                 {.stop =
                      [ui_weak]() {
                          if (auto ui = ui_weak.lock()) (*ui)->invoke_stop_clicked();
                      },
                  .step = [queue_step](int by) { (*queue_step)(by); },
                  .open =
                      [start_playback](const std::string& path, const std::string& title) {
                          const bool web = path.starts_with("https://") || path.starts_with("http://");
                          start_playback(path, StartOptions{.resume = true,
                                                            .queue = web ? mpvx::app::lone_queue(path, title)
                                                                         : mpvx::app::sibling_queue(path, title)});
                      },
                  .queue_edited = [sync_queue_ui]() { (*sync_queue_ui)(); }},
             .notice =
                 [settings_weak](const std::string& text) {
                     if (auto s = settings_weak.lock()) s->show_notice(text);
                 },
             .toast =
                 [settings_weak](const std::string& text, const std::string& button, std::function<void()> fn) {
                     if (auto s = settings_weak.lock()) s->show_action_toast(text, button, std::move(fn));
                 },
             .open_settings =
                 [settings_weak]() {
                     if (auto s = settings_weak.lock()) s->open(mpvx::SettingsPage::Plugins);
                 },
             .folders_changed =
                 [settings_weak]() {
                     if (auto s = settings_weak.lock()) s->library_roots_described();
                 },
             .current_path = [active_media_path]() { return *active_media_path; },
             .play = [play_uri](const std::string& uri) { (*play_uri)(uri); },
             .unfocused =
                 [ui_weak]() {
                     auto ui = ui_weak.lock();
                     return ui && (*ui)->window().is_minimized();
                 },
             .commands_changed =
                 [settings_weak](std::vector<mpvx::app::CommandKey> commands) {
                     if (auto s = settings_weak.lock()) s->keybinds().set_commands(std::move(commands));
                 }});
    }
#endif

    if (!args.open_target.empty()) {
        open_external(args.open_target);
    } else {
        main_window->set_view_mode(AppViewMode::Picker);
    }

    // Platform lifecycle (spec §5.2). Process death runs no destructors, so whatever only lives
    // in memory goes to disk when the app leaves the foreground.
    auto write_state_now = [ui_weak, player, library, state_path, initial_state, renderer_boot, config_persistence, playlist_store]() {
        auto ui = ui_weak.lock();
        if (!ui) return;
        config_persistence->flush();
        playlist_store->flush();
        mpvx::State st = mpvx::app::capture_state(**ui, *player, initial_state);
        if (renderer_boot) st.renderer = renderer_boot->state();
        library->write_file(state_path, mpvx::serialize_state(st));
    };
    if (ports.on_ready) {
        mpvx::app::AppControl control;
        control.open = open_external;
        // Playback stops here, whatever mpv has confirmed so far: a file still opening or a play
        // request on its way would otherwise start in the background. The autoplay countdown
        // stops too, so the next video doesn't start while the app is hidden.
        auto stop_playing = [player, end_hud, publish_playing]() {
            if (player->wants_playing()) (void)player->pause();
            end_hud->cancel_countdown();
            publish_playing();
        };
        control.app_paused = [player, flush_progress_and_frame, stop_playing](bool keep_playing) {
            const auto snap = player->progress_snapshot();
            std::println(stderr, "[mpvx] app paused (keep playing: {}): progress {:.1f}/{:.1f} s{}", keep_playing,
                         snap.position_sec, snap.duration_sec, snap.can_record ? "" : " (not recordable)");
            flush_progress_and_frame(true);
            if (!keep_playing) stop_playing();
        };
        control.app_stopped = [flush_progress_and_frame, write_state_now, stop_playing](bool keep_playing) {
            std::println(stderr, "[mpvx] app stopped (keep playing: {}): writing progress and state", keep_playing);
            if (!keep_playing) stop_playing();
            flush_progress_and_frame(false);
            write_state_now();
        };
        // Halves the demuxer cache (spec §9); mpv applies it to the open file. Thumbnails that
        // aren't on screen go too: their cards read them from disk again.
        control.trim_memory = [player, picker_ui]() {
            picker_ui->drop_offscreen_thumbnails();
            (void)player->set_property_async("demuxer-max-bytes", "32MiB");
            (void)player->set_property_async("demuxer-max-back-bytes", "8MiB");
        };
        control.pip_changed = [ui_weak](bool in_pip) {
            if (auto ui = ui_weak.lock()) {
                (*ui)->set_in_pip(in_pip);
                if (in_pip) (*ui)->set_active_popover(ActivePopover::None);
            }
        };
        control.pause = stop_playing;
        // An explicit target, not a toggle: a double press or a stale button can't undo itself.
        control.set_playing = [player, publish_playing](bool playing) {
            if (playing) {
                if (!player->wants_playing() && (player->is_file_loaded() || player->is_opening())) (void)player->play();
            } else if (player->wants_playing()) {
                (void)player->pause();
            }
            publish_playing();
        };
        control.default_root_changed = [library, config_store, ui_weak]() {
            library->set_roots(config_store->config().library.roots);
            if (auto ui = ui_weak.lock()) (*ui)->set_library_root_missing(library->all_roots_missing());
        };
        ports.on_ready(std::move(control));
    }

#if MPVX_DEBUG_SWITCHES
    // Debug-only visual check (docs/glass-visual-language-ui-spec.md §17): writes a PPM of the
    // window after MPVX_DEBUG_SNAPSHOT_MS (default 3000), then quits if MPVX_DEBUG_SNAPSHOT_QUIT.
    // MPVX_DEBUG_RETURN_MS: return to the library after N ms (shows the mini player when a
    // video was passed on the command line). Android: debug.mpvx.debug_* properties (§5.6).
    using mpvx::platform::debug_flag;
    if (const auto settings_page = debug_flag("debug_settings")) {
        // A page name ("library" or "Library", "MiniPlayer"); anything else opens General.
        std::string name = *settings_page;
        if (!name.empty()) name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
        const auto page = mpvx::enum_cast<SettingsCategory>(
            mpvx::enum_from_name<mpvx::SettingsPage>(name).value_or(mpvx::SettingsPage::General));
        slint::Timer::single_shot(std::chrono::milliseconds(1500), [ui_weak, page]() {
            if (auto ui = ui_weak.lock()) (*ui)->invoke_settings_opened(page);
        });
    }
    if (const auto ret_ms = debug_flag("debug_return_ms")) {
        slint::Timer::single_shot(std::chrono::milliseconds(std::atoi(ret_ms->c_str())), [ui_weak]() {
            if (auto ui = ui_weak.lock()) (*ui)->invoke_return_to_picker_clicked();
        });
    }
    if (const auto snap_path = debug_flag("debug_snapshot"); snap_path && !snap_path->empty()) {
        const auto ms_env = debug_flag("debug_snapshot_ms");
        const int ms = ms_env ? std::atoi(ms_env->c_str()) : 3000;
        const bool quit = debug_flag("debug_snapshot_quit").has_value();
        slint::Timer::single_shot(std::chrono::milliseconds(ms), [ui_weak, path = *snap_path, quit]() {
            auto ui = ui_weak.lock();
            if (!ui) return;
            auto snap = (*ui)->window().take_snapshot();
            if (!snap) std::println(stderr, "[mpvx] debug snapshot: take_snapshot() returned nothing");
            if (snap) {
                if (FILE* f = std::fopen(path.c_str(), "wb")) {
                    std::fprintf(f, "P6 %u %u 255\n", snap->width(), snap->height());
                    for (auto p = snap->begin(); p != snap->end(); ++p) {
                        const unsigned char rgb[3]{p->r, p->g, p->b};
                        std::fwrite(rgb, 1, 3, f);
                    }
                    std::fclose(f);
                    std::println(stderr, "[mpvx] debug snapshot: wrote {} ({}x{})", path, snap->width(), snap->height());
                } else {
                    std::println(stderr, "[mpvx] debug snapshot: cannot open {}", path);
                }
            }
            if (quit) (*ui)->hide();
        });
    }
#endif

    std::println("[mpvx] Launching GUI event loop...");
    main_window->run();

    std::println("[mpvx] Window closed, shutting down...");
#if MPVX_HAS_PLUGINS
    // First, so that nothing below waits for a plugin.
    if (plugins) plugins->begin_shutdown();
#endif
    flush_progress_and_frame(true);
    // A pending debounce and the remembered state go out before T3's own shutdown flush.
    config_persistence->flush();
    // R14: explicit, because callbacks still hold the store here and its destructor may never run.
    playlist_store->flush();
    mpvx::State final_state = mpvx::app::capture_state(*main_window, *player, initial_state);
    if (renderer_boot) {
        renderer_boot->finish_clean();
        final_state.renderer = renderer_boot->state();
    }
    library->write_file(state_path, mpvx::serialize_state(final_state));
    library->shutdown();
#if MPVX_HAS_CLOUD
    // After the thumbnail extractors (which use gdrive://) and before the player (below).
#endif
    const auto render_stats = renderer->stats();
    std::println("[mpvx] Renderer: {} frames rendered, {} pixel-buffer allocations",
                 render_stats.frames_rendered, render_stats.buffer_allocations);
    renderer->shutdown();
    player->shutdown();
#if MPVX_HAS_CLOUD
    cloud->shutdown();  // every mpv handle that registered gdrive:// is gone now
#endif

#if MPVX_HAS_PLUGINS
    if (plugins) plugins->shutdown();
#endif

    // These own each other through their callbacks. Android calls run() again in the same process
    // when the activity is recreated, so every cycle is broken here or the whole app would stay in
    // memory. No-ops, not empty functions: an event posted before the loop ended may still call them.
    player->set_callbacks({});
    config_store->on_dirty = nullptr;
    config_store->on_keymap_changed = nullptr;
    *queue_step = [](int) {};
    *sync_queue_ui = []() {};
    *play_uri = [](const std::string&) {};
    queue_ui->reset();
    playlists_ui->reset();
    picker_ui->set_library(nullptr);

    return 0;
}
