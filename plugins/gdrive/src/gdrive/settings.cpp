#include "gdrive/settings.hpp"

#include "cloud/json.hpp"

#include <algorithm>
#include <cmath>

namespace mpvx::gdrive {

namespace files {
struct SettingsValues {
    std::string save_format, save_container{"mkv"};
    bool save_subtitles{true};
    std::string subtitle_languages;
    double max_active_transfers{1};
    bool resume_transfers_on_start{true};
    std::string staging_dir, ytdlp_path, js_runtime;
};
} // namespace files

std::vector<std::string> split_languages(std::string_view text) {
    std::vector<std::string> out;
    std::string one;
    const auto end = [&] {
        if (!one.empty() && !std::ranges::contains(out, one)) out.push_back(one);
        one.clear();
    };
    for (const char c : text) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (ok) one += c;
        else end();
    }
    end();
    return out;
}

Settings read_settings(std::string_view json) {
    const auto v = cloud::json::read<files::SettingsValues>(json).value_or(files::SettingsValues());
    Settings s;
    s.prefs.save_format = v.save_format;
    s.prefs.mp4_container = v.save_container == "mp4";
    s.prefs.save_subtitles = v.save_subtitles;
    s.prefs.subtitle_languages = split_languages(v.subtitle_languages);
    s.prefs.max_active_transfers = static_cast<int>(std::lround(std::clamp(v.max_active_transfers, 1.0, 3.0)));
    s.prefs.resume_transfers_on_start = v.resume_transfers_on_start;
    s.prefs.staging_dir = v.staging_dir;
    s.prefs.ytdlp_path = v.ytdlp_path;
    s.js_runtime = v.js_runtime;
    return s;
}

} // namespace mpvx::gdrive
