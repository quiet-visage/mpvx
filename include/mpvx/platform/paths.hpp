#pragma once
// Port: application directories (docs/android-port-spec.md §3.3, §6.1).
// One concrete type, defined in exactly one src/platform/<platform>/paths_*.cpp.

#include <concepts>
#include <filesystem>
#include <string>
#include <vector>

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
