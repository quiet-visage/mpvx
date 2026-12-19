// Android Paths backend (docs/android-port-spec.md §3.3, §6.1): directories come from the
// activity (Context.getFilesDir / getExternalFilesDir) via the entry point.
#include "android_platform.hpp"

#include "mpvx/platform/paths.hpp"

#include <atomic>
#include <mutex>
#include <system_error>

namespace mpvx::platform {

namespace {

AppDirs& storage() {
    static AppDirs dirs;
    return dirs;
}

// Shared Movies folder and whether READ_MEDIA_VIDEO (READ_EXTERNAL_STORAGE <= API 32) is
// granted. With the grant, media files there open by path through the FUSE layer (§6.2).
std::mutex g_media_mutex;
std::filesystem::path g_movies_dir;
std::atomic<bool> g_media_granted{false};

} // namespace

void android::set_shared_media(std::filesystem::path movies_dir, bool granted) {
    {
        std::lock_guard lock(g_media_mutex);
        g_movies_dir = std::move(movies_dir);
    }
    g_media_granted.store(granted);
}

bool android::shared_media_granted() noexcept { return g_media_granted.load(); }

void android::set_app_dirs(AppDirs dirs) {
    std::error_code ec;
    for (const auto* p : {&dirs.config, &dirs.state, &dirs.data, &dirs.cache, &dirs.bulk, &dirs.user_import}) {
        if (!p->empty()) std::filesystem::create_directories(*p, ec);
    }
    storage() = std::move(dirs);
}

const AppDirs& Paths::dirs() const noexcept { return storage(); }

static_assert(PathsPort<Paths>);

} // namespace mpvx::platform

namespace mpvx {

// The legacy resolver names used by portable code map onto the app-private directories.
// The XDG arguments are meaningless on Android and ignored.
// The default library root: the shared Movies folder once media access is granted, else the
// app's import folder (adb-writable, task android:push-media).
std::filesystem::path resolve_xdg_videos_dir(std::string_view, std::string_view, std::string_view) {
    {
        std::lock_guard lock(platform::g_media_mutex);
        std::error_code ec;
        if (platform::g_media_granted.load() && !platform::g_movies_dir.empty() &&
            std::filesystem::is_directory(platform::g_movies_dir, ec)) {
            return platform::g_movies_dir;
        }
    }
    const auto& d = platform::Paths{}.dirs();
    return d.default_library_roots.empty() ? d.user_import : std::filesystem::path(d.default_library_roots.front());
}
std::filesystem::path resolve_xdg_state_dir(std::string_view) { return platform::Paths{}.dirs().state; }
std::filesystem::path resolve_xdg_cache_dir(std::string_view) { return platform::Paths{}.dirs().cache; }
std::filesystem::path resolve_xdg_config_dir(std::string_view) { return platform::Paths{}.dirs().config; }
std::filesystem::path resolve_xdg_data_dir(std::string_view) { return platform::Paths{}.dirs().data; }

} // namespace mpvx
