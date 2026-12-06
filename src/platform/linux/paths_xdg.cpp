// Linux Paths backend: XDG base directories (docs/android-port-spec.md §3.3, §6.1).
// The resolve_xdg_* functions declared in mpvx/library.hpp are defined per platform; on Linux
// they read $XDG_*_HOME / $HOME, on Android (src/platform/android/paths_context.cpp) they map
// to the app-private directories handed over at startup.
#if defined(__ANDROID__)
#error "src/platform/linux is never compiled for Android"
#endif

#include "mpvx/library.hpp"
#include "mpvx/platform/paths.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace mpvx {

namespace {

[[nodiscard]] std::string_view trim_ascii_left(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
        sv.remove_prefix(1);
    }
    return sv;
}

[[nodiscard]] std::string_view trim_ascii_right(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] std::string read_small_file(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return {};
    std::string out;
    ifs.seekg(0, std::ios::end);
    const auto sz = ifs.tellg();
    if (sz > 0 && sz < 1024 * 1024) {
        out.resize(static_cast<size_t>(sz));
        ifs.seekg(0, std::ios::beg);
        ifs.read(out.data(), sz);
    }
    return out;
}

} // namespace

std::filesystem::path resolve_xdg_videos_dir(
    std::string_view env_xdg_videos,
    std::string_view user_dirs_content,
    std::string_view home_dir)
{
    if (home_dir.empty()) {
        if (const char* env_home = std::getenv("HOME")) {
            home_dir = env_home;
        }
    }
    if (env_xdg_videos.empty()) {
        if (const char* env_vid = std::getenv("XDG_VIDEOS_DIR")) {
            env_xdg_videos = env_vid;
        }
    }

    if (!env_xdg_videos.empty() && env_xdg_videos.front() == '/') {
        std::filesystem::path p(env_xdg_videos);
        std::error_code ec;
        if (std::filesystem::is_directory(p, ec)) {
            return p;
        }
    }

    std::string file_buf;
    if (user_dirs_content.empty()) {
        std::filesystem::path cfg_dir;
        if (const char* xdg_cfg = std::getenv("XDG_CONFIG_HOME"); xdg_cfg && xdg_cfg[0] != '\0') {
            cfg_dir = xdg_cfg;
        } else if (!home_dir.empty()) {
            cfg_dir = std::filesystem::path(home_dir) / ".config";
        }
        if (!cfg_dir.empty()) {
            file_buf = read_small_file(cfg_dir / "user-dirs.dirs");
            user_dirs_content = file_buf;
        }
    }

    constexpr std::string_view kKeyPrefix = "XDG_VIDEOS_DIR=\"";
    size_t pos = 0;
    while (pos < user_dirs_content.size()) {
        const size_t nl = user_dirs_content.find('\n', pos);
        const std::string_view line = trim_ascii_right(
            trim_ascii_left(nl == std::string_view::npos
                                ? user_dirs_content.substr(pos)
                                : user_dirs_content.substr(pos, nl - pos)));
        pos = (nl == std::string_view::npos) ? user_dirs_content.size() : (nl + 1);

        if (line.empty() || line.front() == '#') {
            continue;
        }
        if (line.starts_with(kKeyPrefix) && line.size() > kKeyPrefix.size() && line.back() == '"') {
            std::string_view raw = line.substr(kKeyPrefix.size(), line.size() - kKeyPrefix.size() - 1);
            std::string expanded;
            if (raw.starts_with("$HOME/")) {
                expanded = std::string(home_dir) + std::string(raw.substr(5));
            } else if (raw == "$HOME") {
                expanded = std::string(home_dir);
            } else if (raw.starts_with("${HOME}/")) {
                expanded = std::string(home_dir) + std::string(raw.substr(7));
            } else if (raw == "${HOME}") {
                expanded = std::string(home_dir);
            } else {
                expanded = std::string(raw);
            }
            if (!expanded.empty()) {
                std::filesystem::path candidate(expanded);
                std::error_code ec;
                if (std::filesystem::is_directory(candidate, ec)) {
                    return candidate;
                }
            }
        }
    }

    if (!home_dir.empty()) {
        std::filesystem::path fallback = std::filesystem::path(home_dir) / "Videos";
        std::error_code ec;
        if (std::filesystem::is_directory(fallback, ec)) {
            return fallback;
        }
        return std::filesystem::path(home_dir);
    }
    return std::filesystem::current_path();
}

std::filesystem::path resolve_xdg_state_dir(std::string_view home_dir) {
    if (const char* xdg_state = std::getenv("XDG_STATE_HOME"); xdg_state && xdg_state[0] != '\0') {
        return std::filesystem::path(xdg_state) / "mpvx";
    }
    if (home_dir.empty()) {
        if (const char* env_home = std::getenv("HOME")) {
            home_dir = env_home;
        }
    }
    if (!home_dir.empty()) {
        return std::filesystem::path(home_dir) / ".local" / "state" / "mpvx";
    }
    return std::filesystem::temp_directory_path() / "mpvx-state";
}

std::filesystem::path resolve_xdg_data_dir(std::string_view home_dir) {
    if (const char* xdg_data = std::getenv("XDG_DATA_HOME"); xdg_data && xdg_data[0] != '\0') {
        return std::filesystem::path(xdg_data) / "mpvx";
    }
    if (home_dir.empty()) {
        if (const char* env_home = std::getenv("HOME")) {
            home_dir = env_home;
        }
    }
    if (!home_dir.empty()) {
        return std::filesystem::path(home_dir) / ".local" / "share" / "mpvx";
    }
    return std::filesystem::temp_directory_path() / "mpvx-data";
}

std::filesystem::path resolve_xdg_config_dir(std::string_view home_dir) {
    if (const char* xdg_config = std::getenv("XDG_CONFIG_HOME"); xdg_config && xdg_config[0] != '\0') {
        return std::filesystem::path(xdg_config) / "mpvx";
    }
    if (home_dir.empty()) {
        if (const char* env_home = std::getenv("HOME")) {
            home_dir = env_home;
        }
    }
    if (!home_dir.empty()) {
        return std::filesystem::path(home_dir) / ".config" / "mpvx";
    }
    return std::filesystem::temp_directory_path() / "mpvx-config";
}

std::filesystem::path resolve_xdg_cache_dir(std::string_view home_dir) {
    if (const char* xdg_cache = std::getenv("XDG_CACHE_HOME"); xdg_cache && xdg_cache[0] != '\0') {
        return std::filesystem::path(xdg_cache) / "mpvx";
    }
    if (home_dir.empty()) {
        if (const char* env_home = std::getenv("HOME")) {
            home_dir = env_home;
        }
    }
    if (!home_dir.empty()) {
        return std::filesystem::path(home_dir) / ".cache" / "mpvx";
    }
    return std::filesystem::temp_directory_path() / "mpvx-cache";
}

} // namespace mpvx

namespace mpvx::platform {

const AppDirs& Paths::dirs() const noexcept {
    static const AppDirs dirs = [] {
        AppDirs d;
        d.config = resolve_xdg_config_dir();
        d.state = resolve_xdg_state_dir();
        d.data = resolve_xdg_data_dir();
        d.cache = resolve_xdg_cache_dir();
        d.bulk = d.cache;
        d.user_import = d.config;
        d.default_library_roots = {resolve_xdg_videos_dir().string()};
        return d;
    }();
    return dirs;
}

static_assert(PathsPort<Paths>);

} // namespace mpvx::platform
