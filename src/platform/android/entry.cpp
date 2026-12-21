// Android composition root (docs/android-port-spec.md §3.5, §5.1).
//
// Startup: MpvxActivity (Kotlin) loads libmpvx.so, which records the JavaVM in JNI_OnLoad, then
// hands over the activity, its directories and the launch intent's target through nativeInit()
// before NativeActivity starts. Slint's runtime library (libslint_cpp.so) owns android_main: it
// installs the Android platform and calls slint_main() below on the native app thread, which is
// the Slint GUI thread. slint_main() builds the Android ports and runs the portable app.
//
// Java -> native events (intents, lifecycle, picture-in-picture, audio interruptions) arrive on
// the Java UI thread and are posted to the Slint loop, where they reach the app through
// AppControl.
#include "android_platform.hpp"
#include "jni_bridge.hpp"

#include "app/app_run.hpp"
#include "mpvx/platform/paths.hpp"
#include "mpvx/player.hpp"

#include <jni.h>
#include <slint.h>

#include <atomic>
#include <filesystem>
#include <mutex>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <utility>

extern "C" {
// libavcodec (shared, from the mpv-android build): MediaCodec needs the JavaVM before mpv
// initializes, or hardware decoding silently falls back to software (spec §5.3.2, C11).
int av_jni_set_java_vm(void* vm, void* log_ctx);
// FFmpeg's "content" protocol (ContentResolver.openFileDescriptor through JNI) needs the app's
// Context as a global reference (spec §6.2).
int av_jni_set_android_app_ctx(void* app_ctx, void* log_ctx);
}

namespace {

namespace android = mpvx::platform::android;
namespace jni = mpvx::platform::android::jni;

struct InitData {
    std::string files_dir;
    std::string cache_dir;
    std::string external_files_dir;
    std::string movies_dir;
    bool media_granted{false};
    int sdk_int{0};
};
InitData g_init;

// Set while app::run() is between on_ready and its return (Slint thread only reads/writes the
// control; the flag gates posting from the Java thread).
std::atomic<bool> g_app_ready{false};
mpvx::app::AppControl g_control; // Slint thread only

// A target that arrived (nativeInit, onNewIntent) before the app was ready.
std::mutex g_pending_mutex;
std::string g_pending_target;

std::string prop_or(const char* name, std::string fallback) {
    auto v = android::debug_prop(name);
    return v.empty() ? std::move(fallback) : v;
}

// Posts `fn` to the Slint loop if the app is running; dropped otherwise (nothing to act on).
template <class F>
void post_to_app(F&& fn) {
    if (!g_app_ready.load()) return;
    slint::invoke_from_event_loop([fn = std::forward<F>(fn)]() mutable {
        if (g_app_ready.load()) fn(g_control);
    });
}

void adjust_player_options(mpvx::PlayerOptions& opts) {
    // hwdec: MediaCodec with the AImageReader GL interop (S3); config "auto"/"auto-safe" maps to
    // it, an explicit choice ("no", "mediacodec-copy") is kept. debug.mpvx.hwdec overrides.
    if (opts.hwdec.starts_with("auto")) opts.hwdec = "mediacodec";
    opts.hwdec = prop_or("hwdec", opts.hwdec);
    opts.ytdl = false;         // no yt-dlp on Android (§7.4)
    opts.terminal_log = false; // stdout goes to logcat; mpv's own log via log_level
    opts.log_level = prop_or("mpvlog", "warn");
    opts.extra_options = {
        // AudioTrack first, as mpv-android does. With AAudio, a seek or file change while paused
        // flushes the paused stream, after which AAudioStream_getTimestamp keeps failing
        // (INVALID_STATE): mpv's ao_aaudio reuses its last position, the reported delay grows as
        // fast as audio plays, and the audio clock stops. Sound goes on; video and time-pos freeze.
        {"ao", "audiotrack,opensles,aaudio"},
        {"input-default-bindings", "no"},
        // Demuxer cache (§9): forward 64 MiB, back 16 MiB.
        {"demuxer-max-bytes", "64MiB"},
        {"demuxer-max-back-bytes", "16MiB"},
        {"vd-lavc-film-grain", "cpu"},
        // Bilinear scaling, no dithering or linear-light downscaling: mpv's default scalers cost
        // ~5 ms per 1080p frame on a Mali-G68, enough to miss 60 fps frames (§5.4).
        {"profile", "fast"},
    };
    // debug.mpvx.mpvopts="key=value,key=value": extra mpv options for tuning on a device.
    const std::string mpvopts = prop_or("mpvopts", "");
    if (!mpvopts.empty()) std::println("[mpvx] debug.mpvx.mpvopts: {}", mpvopts);
    for (std::string_view rest = mpvopts; !rest.empty();) {
        const auto comma = rest.find(',');
        const std::string_view item = rest.substr(0, comma);
        rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        if (const auto eq = item.find('='); eq != std::string_view::npos && eq > 0) {
            opts.extra_options.emplace_back(std::string(item.substr(0, eq)), std::string(item.substr(eq + 1)));
        }
    }
}

} // namespace

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
    jni::set_vm(vm);
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT void JNICALL Java_dev_mpvx_android_MpvxActivity_nativeInit(
    JNIEnv* env, jobject activity, jstring files_dir, jstring cache_dir, jstring external_files_dir,
    jstring movies_dir, jboolean media_granted, jint sdk_int, jstring target) {
    jni::set_activity(env, activity);
    g_init.files_dir = jni::to_string(env, files_dir);
    g_init.cache_dir = jni::to_string(env, cache_dir);
    g_init.external_files_dir = jni::to_string(env, external_files_dir);
    g_init.movies_dir = jni::to_string(env, movies_dir);
    g_init.media_granted = media_granted == JNI_TRUE;
    g_init.sdk_int = sdk_int;
    std::lock_guard lock(g_pending_mutex);
    g_pending_target = jni::to_string(env, target);
}

// onNewIntent (VIEW/SEND while running) and the debug launch target.
extern "C" JNIEXPORT void JNICALL Java_dev_mpvx_android_MpvxActivity_nativeOpen(JNIEnv* env, jobject /*self*/,
                                                                               jstring target) {
    std::string t = jni::to_string(env, target);
    if (t.empty()) return;
    if (!g_app_ready.load()) {
        std::lock_guard lock(g_pending_mutex);
        g_pending_target = std::move(t);
        return;
    }
    post_to_app([t = std::move(t)](mpvx::app::AppControl& c) {
        if (c.open) c.open(t);
    });
}

// Lifecycle and system events (spec §5.2, §5.4, §8.6). `arg` depends on the event.
enum class NativeEvent : int {
    Pause = 0,            // Activity.onPause; arg: keep playing (entering picture-in-picture)
    Stop = 1,             // Activity.onStop
    TrimMemory = 2,       // onTrimMemory (RUNNING_LOW or worse)
    PipChanged = 3,       // arg: in picture-in-picture
    MediaPermission = 4,  // arg: READ_MEDIA_VIDEO granted
    AudioInterrupted = 5, // ACTION_AUDIO_BECOMING_NOISY or audio focus loss: pause
    SetPlaying = 6,       // arg: play (true) or pause; PiP/notification buttons, focus regained
};

extern "C" JNIEXPORT void JNICALL Java_dev_mpvx_android_MpvxActivity_nativeOnEvent(JNIEnv* /*env*/, jobject /*self*/,
                                                                                  jint event, jboolean arg) {
    const bool flag = arg == JNI_TRUE;
    switch (static_cast<NativeEvent>(event)) {
        case NativeEvent::Pause:
            post_to_app([flag](mpvx::app::AppControl& c) {
                if (c.app_paused) c.app_paused(flag);
            });
            break;
        case NativeEvent::Stop:
            post_to_app([flag](mpvx::app::AppControl& c) {
                if (c.app_stopped) c.app_stopped(flag);
            });
            break;
        case NativeEvent::TrimMemory:
            post_to_app([](mpvx::app::AppControl& c) {
                if (c.trim_memory) c.trim_memory();
            });
            break;
        case NativeEvent::PipChanged:
            post_to_app([flag](mpvx::app::AppControl& c) {
                if (c.pip_changed) c.pip_changed(flag);
            });
            break;
        case NativeEvent::MediaPermission: {
            std::string movies;
            {
                std::lock_guard lock(g_pending_mutex);
                movies = g_init.movies_dir;
            }
            android::set_shared_media(movies, flag);
            post_to_app([](mpvx::app::AppControl& c) {
                if (c.default_root_changed) c.default_root_changed();
            });
            break;
        }
        case NativeEvent::AudioInterrupted:
            post_to_app([](mpvx::app::AppControl& c) {
                if (c.pause) c.pause();
            });
            break;
        case NativeEvent::SetPlaying:
            post_to_app([flag](mpvx::app::AppControl& c) {
                if (c.set_playing) c.set_playing(flag);
            });
            break;
    }
}

extern "C" void slint_main() {
    namespace fs = std::filesystem;
    android::start_logcat_pipe();
    std::println("[mpvx] slint_main: sdk={} files={} external={} movies={} media={}", g_init.sdk_int,
                 g_init.files_dir, g_init.external_files_dir, g_init.movies_dir, g_init.media_granted);

    {
        const fs::path files = g_init.files_dir;
        const fs::path external = g_init.external_files_dir.empty() ? files : fs::path(g_init.external_files_dir);
        mpvx::platform::AppDirs dirs;
        dirs.config = files / "config";
        dirs.state = files / "state";
        dirs.data = files / "data";
        dirs.cache = g_init.cache_dir.empty() ? files / "cache" : fs::path(g_init.cache_dir);
        dirs.bulk = external / "bulk";
        dirs.user_import = external / "import";
        dirs.default_library_roots = {dirs.user_import.string()};
        android::set_app_dirs(std::move(dirs));
        android::set_shared_media(g_init.movies_dir, g_init.media_granted);
    }
    android::configure_fonts(mpvx::platform::Paths{}.dirs().cache.string());

    if (JavaVM* vm = jni::vm()) {
        av_jni_set_java_vm(vm, nullptr);
        // Lives as long as the process; FFmpeg keeps the pointer.
        static jobject app_ctx = [] {
            JNIEnv* env = jni::env();
            jobject activity = jni::activity();
            if (env == nullptr || activity == nullptr) return jobject{nullptr};
            jclass cls = env->GetObjectClass(activity);
            jmethodID get = env->GetMethodID(cls, "getApplicationContext", "()Landroid/content/Context;");
            jobject local = get != nullptr ? env->CallObjectMethod(activity, get) : nullptr;
            jni::check_exception(env, "getApplicationContext");
            jobject global = local != nullptr ? env->NewGlobalRef(local) : nullptr;
            if (local != nullptr) env->DeleteLocalRef(local);
            env->DeleteLocalRef(cls);
            return global;
        }();
        if (app_ctx == nullptr || av_jni_set_android_app_ctx(app_ctx, nullptr) < 0) {
            std::println(stderr, "[mpvx] content:// playback unavailable: no application context for FFmpeg");
        }
    } else {
        std::println(stderr, "[mpvx] no JavaVM: MediaCodec hardware decoding unavailable");
    }

    mpvx::app::AppPorts ports;
    ports.renderer_label = "Skia on OpenGL ES (Android)";
    ports.adjust_player_options = &adjust_player_options;
    ports.source_factory = [](std::string_view uri) { return android::make_saf_tree_source(uri); };
    ports.touch_mode = true;
    ports.playing_changed = [](bool playing) {
        // Keep-screen-on, audio focus and the PiP play/pause action follow playback (§9, §5.4).
        jni::call_void("onPlayingChanged", "(Z)V", static_cast<jboolean>(playing ? JNI_TRUE : JNI_FALSE));
    };
    ports.video_aspect_changed = [](double aspect) {
        jni::call_void("onVideoAspectChanged", "(D)V", static_cast<jdouble>(aspect));
    };
    ports.player_view_changed = [](bool in_player) {
        jni::call_void("onPlayerViewChanged", "(Z)V", static_cast<jboolean>(in_player ? JNI_TRUE : JNI_FALSE));
    };
    ports.adjust_brightness = [](float delta) {
        // JNI reads a float argument as a double: C varargs promote it.
        jni::call_void("adjustBrightness", "(F)V", static_cast<jdouble>(delta));
    };
    // Background audio (§5.4): MpvxActivity keeps playing on stop and runs PlaybackService.
    ports.media_title_changed = [](const std::string& title) {
        JNIEnv* env = jni::env();
        if (env == nullptr) return;
        jstring jtitle = jni::to_jstring(env, title);
        jni::call_void("onMediaTitle", "(Ljava/lang/String;)V", jtitle);
        env->DeleteLocalRef(jtitle);
    };
    ports.background_audio_changed = [](bool enabled) {
        jni::call_void("onBackgroundAudioChanged", "(Z)V", static_cast<jboolean>(enabled ? JNI_TRUE : JNI_FALSE));
    };
    ports.play_audio_in_background = []() { jni::call_void("playAudioInBackground", "()V"); };
    ports.on_ready = [](mpvx::app::AppControl control) {
        g_control = std::move(control);
        g_app_ready.store(true);
        // A VIEW intent that arrived while the app was starting.
        std::string late;
        {
            std::lock_guard lock(g_pending_mutex);
            late = std::exchange(g_pending_target, {});
        }
        if (!late.empty() && g_control.open) g_control.open(late);
    };

    mpvx::app::AppArgs args;
    {
        std::lock_guard lock(g_pending_mutex);
        args.open_target = std::exchange(g_pending_target, {});
    }
    // debug.mpvx.file: play this file at launch (task android:prop NAME=file VALUE=...).
    if (args.open_target.empty()) {
        args.open_target = android::debug_prop("file");
        if (!args.open_target.empty()) std::println(stderr, "[mpvx] opening debug.mpvx.file: {}", args.open_target);
    }

    const int rc = mpvx::app::run(ports, args);
    g_app_ready.store(false);
    g_control = {};
    std::println("[mpvx] app finished ({})", rc);
}
