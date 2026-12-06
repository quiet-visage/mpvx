// Android composition root (docs/android-port-spec.md §3.5, §5.1), Phase 1 "hello video".
//
// Startup: MpvxActivity (Kotlin) loads libmpvx.so, which records the JavaVM in JNI_OnLoad, then
// hands over the app directories through nativeInit() before NativeActivity starts. Slint's
// runtime library (libslint_cpp.so) owns android_main: it installs the Android platform and calls
// slint_main() below on the native app thread, which is the Slint GUI thread.
//
// Phase 1 plays one file: debug.mpvx.file if set (task android:prop NAME=file VALUE=...),
// otherwise <externalFilesDir>/import/clip-1080p.mp4 (task android:push-media).
#include "android_platform.hpp"

#include "app-window.h"
#include "mpvx/gl_renderer.hpp"
#include "mpvx/platform/gl_context.hpp"
#include "mpvx/platform/paths.hpp"
#include "mpvx/player.hpp"
#include "mpvx/renderer.hpp"
#include "mpvx/thread_check.hpp"

#include <jni.h>
#include <mpv/client.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <print>
#include <string>
#include <string_view>

extern "C" {
// libavcodec (shared, from the mpv-android build): MediaCodec needs the JavaVM before mpv
// initializes, or hardware decoding silently falls back to software (spec §5.3.2, C11).
int av_jni_set_java_vm(void* vm, void* log_ctx);
}

namespace {

struct InitData {
    JavaVM* vm{nullptr};
    std::string files_dir;
    std::string cache_dir;
    std::string external_files_dir;
    int sdk_int{0};
};
InitData g_init;

std::string jstring_to_string(JNIEnv* env, jstring s) {
    if (s == nullptr) return {};
    const char* chars = env->GetStringUTFChars(s, nullptr);
    std::string out = chars != nullptr ? chars : "";
    if (chars != nullptr) env->ReleaseStringUTFChars(s, chars);
    return out;
}

std::string mpv_prop(mpv_handle* mpv, const char* name) {
    char* v = mpv_get_property_string(mpv, name);
    std::string out = v != nullptr ? v : "n/a";
    mpv_free(v);
    return out;
}

void log_playback_stats(mpv_handle* mpv, const char* tag) {
    std::println("[mpvx] {}: hwdec-current={} frame-drop-count={} decoder-frame-drop-count={} "
                 "vo-delayed-frame-count={} estimated-vf-fps={} video-params/w={} video-params/h={} "
                 "time-pos={} eof-reached={}",
                 tag, mpv_prop(mpv, "hwdec-current"), mpv_prop(mpv, "frame-drop-count"),
                 mpv_prop(mpv, "decoder-frame-drop-count"), mpv_prop(mpv, "vo-delayed-frame-count"),
                 mpv_prop(mpv, "estimated-vf-fps"), mpv_prop(mpv, "video-params/w"),
                 mpv_prop(mpv, "video-params/h"), mpv_prop(mpv, "time-pos"), mpv_prop(mpv, "eof-reached"));
}

std::string prop_or(const char* name, std::string fallback) {
    auto v = mpvx::platform::android::debug_prop(name);
    return v.empty() ? std::move(fallback) : v;
}

} // namespace

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
    g_init.vm = vm;
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT void JNICALL Java_dev_mpvx_android_MpvxActivity_nativeInit(
    JNIEnv* env, jobject /*activity*/, jstring files_dir, jstring cache_dir, jstring external_files_dir, jint sdk_int) {
    g_init.files_dir = jstring_to_string(env, files_dir);
    g_init.cache_dir = jstring_to_string(env, cache_dir);
    g_init.external_files_dir = jstring_to_string(env, external_files_dir);
    g_init.sdk_int = sdk_int;
}

extern "C" void slint_main() {
    namespace platform = mpvx::platform;
    namespace fs = std::filesystem;
    platform::android::start_logcat_pipe();
    std::println("[mpvx] slint_main: sdk={} files={} external={}", g_init.sdk_int, g_init.files_dir,
                 g_init.external_files_dir);

    {
        const fs::path files = g_init.files_dir;
        const fs::path external = g_init.external_files_dir.empty() ? files : fs::path(g_init.external_files_dir);
        platform::AppDirs dirs;
        dirs.config = files / "config";
        dirs.state = files / "state";
        dirs.data = files / "data";
        dirs.cache = g_init.cache_dir.empty() ? files / "cache" : fs::path(g_init.cache_dir);
        dirs.bulk = external;
        dirs.user_import = external / "import";
        dirs.default_library_roots = {dirs.user_import.string()};
        platform::android::set_app_dirs(std::move(dirs));
    }

    if (g_init.vm != nullptr) {
        av_jni_set_java_vm(g_init.vm, nullptr);
    } else {
        std::println(stderr, "[mpvx] no JavaVM: MediaCodec hardware decoding unavailable");
    }

    auto ui = MainWindow::create();
    mpvx::mark_gui_thread();
    ui->set_view_mode(AppViewMode::Player);
    ui->set_hud_visible(true);

    auto player = std::make_shared<mpvx::Player>();
    mpvx::PlayerOptions opts;
    opts.hwdec = prop_or("hwdec", "mediacodec");
    opts.ytdl = false;
    opts.terminal_log = false;
    opts.log_level = prop_or("mpvlog", "info");
    const std::string mpvopts = prop_or("mpvopts", "");
    if (!mpvopts.empty()) std::println("[mpvx] debug.mpvx.mpvopts: {}", mpvopts);
    opts.extra_options = {
        {"ao", "aaudio,opensles,audiotrack"},
        {"input-default-bindings", "no"},
        {"demuxer-max-bytes", "64MiB"},
        {"demuxer-max-back-bytes", "16MiB"},
        {"vd-lavc-film-grain", "cpu"},
        // Bilinear scaling, no dithering or linear-light downscaling: mpv's default scalers cost
        // ~5 ms per 1080p frame on a Mali-G68, enough to miss 60 fps frames.
        {"profile", "fast"},
    };
    // debug.mpvx.mpvopts="key=value,key=value": extra mpv options for tuning on a device.
    for (std::string_view rest = mpvopts; !rest.empty();) {
        const auto comma = rest.find(',');
        const std::string_view item = rest.substr(0, comma);
        rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        if (const auto eq = item.find('='); eq != std::string_view::npos && eq > 0) {
            opts.extra_options.emplace_back(std::string(item.substr(0, eq)), std::string(item.substr(eq + 1)));
        }
    }
    if (auto res = player->initialize(opts); !res) {
        std::println(stderr, "[mpvx] player init failed: {}", res.error().message);
        return;
    }

    slint::ComponentWeakHandle<MainWindow> weak_ui(ui);
    auto renderer = std::make_shared<mpvx::GlVideoRenderer>(
        player->handle(),
        [weak_ui](slint::Image image) {
            if (auto ui = weak_ui.lock()) {
                (*ui)->set_video_frame(std::move(image));
            }
        },
        [weak_ui] {
            if (auto ui = weak_ui.lock()) (*ui)->window().request_redraw();
        });
    if (auto res = renderer->attach(ui->window()); !res) {
        std::println(stderr, "[mpvx] GL video renderer unavailable: {}", res.error().message);
    }

    // Render target = largest rectangle of the video's aspect inside the window (as on desktop).
    auto video_aspect = std::make_shared<double>(0.0);
    auto fit_target = [weak_ui, renderer, video_aspect] {
        auto ui = weak_ui.lock();
        if (!ui) return;
        const auto size = (*ui)->window().size();
        const auto [w, h] = mpvx::fit_aspect(static_cast<int>(size.width), static_cast<int>(size.height), *video_aspect);
        renderer->set_target_size(w, h);
    };

    mpvx::PlayerCallbacks cb;
    cb.on_file_loaded = [weak_ui](const std::string& filename) {
        slint::invoke_from_event_loop([weak_ui, filename] {
            if (auto ui = weak_ui.lock()) {
                (*ui)->set_has_video(true);
                (*ui)->set_media_title(slint::SharedString(fs::path(filename).filename().string()));
            }
        });
    };
    cb.on_video_size = [video_aspect, fit_target](mpvx::VideoDisplaySize size) {
        slint::invoke_from_event_loop([video_aspect, fit_target, size] {
            *video_aspect = size.aspect();
            fit_target();
        });
    };
    cb.on_state_changed = [weak_ui](mpvx::PlaybackState state) {
        slint::invoke_from_event_loop([weak_ui, state] {
            if (auto ui = weak_ui.lock()) (*ui)->set_is_playing(state == mpvx::PlaybackState::Playing);
        });
    };
    cb.on_error = [](const std::string& msg) { std::println(stderr, "[mpvx] playback error: {}", msg); };
    player->set_callbacks(std::move(cb));

    ui->on_play_pause_clicked([player] { (void)player->toggle_pause(); });

    // Window size changes (rotation, split screen) and periodic playback stats for logcat.
    slint::Timer resize_timer;
    auto last_size = std::make_shared<slint::PhysicalSize>(slint::Size<uint32_t>{0, 0});
    resize_timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(250), [weak_ui, last_size, fit_target] {
        auto ui = weak_ui.lock();
        if (!ui) return;
        const auto size = (*ui)->window().size();
        if (size.width != last_size->width || size.height != last_size->height) {
            *last_size = size;
            fit_target();
        }
    });
    slint::Timer stats_timer;
    auto summary_done = std::make_shared<bool>(false);
    stats_timer.start(slint::TimerMode::Repeated, std::chrono::seconds(5), [player, renderer, summary_done] {
        mpv_handle* mpv = player->handle();
        if (mpv == nullptr) return;
        log_playback_stats(mpv, "stats");
        const auto rs = renderer->stats();
        std::println("[mpvx] renderer: frames_rendered={} contexts_created={} long_gaps={} max_gap_ms={:.1f} "
                     "max_mpv_ms={:.1f} avg_mpv_ms={:.2f} max_ui_ms={:.1f}",
                     rs.frames_rendered, rs.contexts_created, rs.long_gaps, rs.max_gap_us / 1000.0,
                     rs.max_mpv_us / 1000.0, rs.avg_mpv_us / 1000.0, rs.max_ui_us / 1000.0);
        if (!*summary_done && mpv_prop(mpv, "eof-reached") == "yes") {
            *summary_done = true;
            log_playback_stats(mpv, "playback-summary");
        }
    });

    // Playback starts once the renderer has an mpv render context (vo=libmpv needs one). When the
    // context is recreated after the GL surface was lost, the video track is reloaded so mpv's
    // video output binds to the new context.
    const std::string file =
        prop_or("file", (platform::Paths{}.dirs().user_import / "clip-1080p.mp4").string());
    auto started = std::make_shared<bool>(false);
    // The file opens paused and starts once its first frame has been painted: the first paint
    // (shader compilation, texture setup) takes ~100 ms, which would cost a dropped frame.
    auto start_gate = std::make_shared<slint::Timer>();
    // Freeing the render context makes mpv drop the video track; it is selected again once a new
    // context exists (background -> foreground).
    auto saved_vid = std::make_shared<std::string>();
    renderer->set_lost_callback([player, saved_vid] {
        *saved_vid = mpv_prop(player->handle(), "vid");
        std::println("[mpvx] GL surface lost: video track {} released", *saved_vid);
    });
    renderer->set_ready_callback([player, file, started, start_gate, renderer, saved_vid] {
        if (*started) {
            if (!saved_vid->empty() && *saved_vid != "no" && *saved_vid != "n/a") {
                std::println("[mpvx] render context recreated: selecting video track {} again", *saved_vid);
                const char* vid = saved_vid->c_str(); // mpv copies the value before returning
                (void)mpv_set_property_async(player->handle(), 0, "vid", MPV_FORMAT_STRING, &vid);
            }
            return;
        }
        *started = true;
        std::println("[mpvx] playing {}", file);
        if (auto res = player->load_file(file); !res) {
            std::println(stderr, "[mpvx] load_file failed: {}", res.error().message);
            return;
        }
        (void)player->pause();
        auto first_frame_at = std::make_shared<std::chrono::steady_clock::time_point>();
        start_gate->start(slint::TimerMode::Repeated, std::chrono::milliseconds(20),
                          [player, renderer, start_gate, first_frame_at] {
            if (!player->is_file_loaded() || renderer->frames_rendered() == 0) return;
            const auto now = std::chrono::steady_clock::now();
            if (*first_frame_at == std::chrono::steady_clock::time_point{}) *first_frame_at = now;
            if (now - *first_frame_at < std::chrono::milliseconds(500)) return;
            start_gate->stop();
            (void)player->play();
        });
    });

    ui->run();

    std::println("[mpvx] event loop finished");
    log_playback_stats(player->handle(), "exit");
    stats_timer.stop();
    resize_timer.stop();
    renderer->shutdown();
    player->shutdown();
}
