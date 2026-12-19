#pragma once
// Port: application directories (docs/android-port-spec.md §3.3, §6.1).
// One concrete type, defined in exactly one src/platform/<platform>/paths_*.cpp.

#include <concepts>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx {

// Directory resolvers. Defined per platform: src/platform/linux/paths_xdg.cpp reads the XDG
// environment; src/platform/android/paths_context.cpp maps them to app-private directories.
[[nodiscard]] std::filesystem::path resolve_xdg_videos_dir(
    std::string_view env_xdg_videos = {},
    std::string_view user_dirs_content = {},
    std::string_view home_dir = {});
[[nodiscard]] std::filesystem::path resolve_xdg_state_dir(std::string_view home_dir = {});
[[nodiscard]] std::filesystem::path resolve_xdg_cache_dir(std::string_view home_dir = {});
[[nodiscard]] std::filesystem::path resolve_xdg_config_dir(std::string_view home_dir = {});
// $XDG_DATA_HOME/mpvx, default ~/.local/share/mpvx: user data such as playlists
// (docs/playlists-queue-spec.md §5.2).
[[nodiscard]] std::filesystem::path resolve_xdg_data_dir(std::string_view home_dir = {});

} // namespace mpvx

namespace mpvx::platform {

struct AppDirs {
    std::filesystem::path config;      // linux: $XDG_CONFIG_HOME/mpvx  android: filesDir/config
    std::filesystem::path state;       // linux: $XDG_STATE_HOME/mpvx   android: filesDir/state
    std::filesystem::path data;        // linux: $XDG_DATA_HOME/mpvx    android: filesDir/data
    std::filesystem::path cache;       // linux: $XDG_CACHE_HOME/mpvx   android: cacheDir
    std::filesystem::path bulk;        // large staged files. linux: cache  android: externalFilesDir
    std::filesystem::path user_import; // adb-writable drop dir. linux: config  android: externalFilesDir/import
    std::vector<std::string> default_library_roots; // linux: XDG videos  android: externalFilesDir/import
};

template <class T>
concept PathsPort = requires(const T& t) {
    { t.dirs() } -> std::same_as<const AppDirs&>;
};

class Paths final {
public:
    [[nodiscard]] const AppDirs& dirs() const noexcept;
};

} // namespace mpvx::platform
