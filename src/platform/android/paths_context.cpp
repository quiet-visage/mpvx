// Android Paths backend (docs/android-port-spec.md §3.3, §6.1): directories come from the
// activity (Context.getFilesDir / getExternalFilesDir) via the entry point.
#include "android_platform.hpp"

#include "mpvx/library.hpp"

#include <system_error>

namespace mpvx::platform {

namespace {

AppDirs& storage() {
    static AppDirs dirs;
    return dirs;
}

} // namespace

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
std::filesystem::path resolve_xdg_videos_dir(std::string_view, std::string_view, std::string_view) {
    const auto& d = platform::Paths{}.dirs();
    return d.default_library_roots.empty() ? d.user_import : std::filesystem::path(d.default_library_roots.front());
}
std::filesystem::path resolve_xdg_state_dir(std::string_view) { return platform::Paths{}.dirs().state; }
std::filesystem::path resolve_xdg_cache_dir(std::string_view) { return platform::Paths{}.dirs().cache; }
std::filesystem::path resolve_xdg_config_dir(std::string_view) { return platform::Paths{}.dirs().config; }
std::filesystem::path resolve_xdg_data_dir(std::string_view) { return platform::Paths{}.dirs().data; }

} // namespace mpvx
