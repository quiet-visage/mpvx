// Subtitle fonts (docs/android-port-spec.md §5.4). The pinned libass uses fontconfig, which has
// no configuration on Android. A small fonts.conf points it at /system/fonts and maps the generic
// families to fonts every device ships (Roboto, Noto), so subtitles render without bundling
// a font in the APK. fontconfig's cache goes under the app's cache dir (rebuilt if cleared).
#include "android_platform.hpp"

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <print>
#include <system_error>

namespace mpvx::platform::android {

void configure_fonts(const std::string& cache_dir) {
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(cache_dir) / "fontconfig";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path conf = dir / "fonts.conf";
    const std::string content = std::format(R"(<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
  <dir>/system/fonts</dir>
  <dir>/product/fonts</dir>
  <cachedir>{}</cachedir>
  <alias><family>sans-serif</family><prefer><family>Roboto</family><family>Noto Sans</family><family>Noto Sans CJK JP</family></prefer></alias>
  <alias><family>serif</family><prefer><family>Noto Serif</family></prefer></alias>
  <alias><family>monospace</family><prefer><family>Droid Sans Mono</family><family>Cutive Mono</family></prefer></alias>
</fontconfig>
)",
                                              (dir / "cache").string());
    {
        std::ofstream out(conf, std::ios::binary | std::ios::trunc);
        out << content;
        if (!out) {
            std::println(stderr, "[mpvx] fonts: cannot write {}", conf.string());
            return;
        }
    }
    ::setenv("FONTCONFIG_FILE", conf.c_str(), 1);
}

} // namespace mpvx::platform::android
