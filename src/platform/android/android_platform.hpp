#pragma once
// Android backend internals shared by src/platform/android/*.cpp. Never included by portable code.
#if !defined(__ANDROID__)
#error "src/platform/android is only compiled for Android"
#endif

#include "mpvx/platform/paths.hpp"

#include <memory>
#include <string>
#include <string_view>

struct mpv_handle;

namespace mpvx {
class LibrarySource;
}

namespace mpvx::platform::android {

// Called once by the entry point, before anything reads platform::Paths.
void set_app_dirs(AppDirs dirs);

// The shared Movies folder and whether the media read permission is granted (spec §6.2).
void set_shared_media(std::filesystem::path movies_dir, bool granted);
[[nodiscard]] bool shared_media_granted() noexcept;

// Redirects fds 1 and 2 into logcat (tag "mpvx"; stderr lines at WARN). Idempotent.
void start_logcat_pipe();

// Reads system property `debug.mpvx.<name>` (set with `task android:prop`). Empty if unset.
[[nodiscard]] std::string debug_prop(const char* name);

// content:// (spec §6.2): a readable fd from ContentResolver, or -1. Any thread. mpv opens
// content:// itself, through FFmpeg's "content" protocol; this is for the library's own reads.
[[nodiscard]] int open_content_fd(std::string_view uri);

// Library source over a Storage Access Framework tree (spec §6.2), for content:// tree URIs
// (root or any folder below it). Null for other URIs.
[[nodiscard]] std::shared_ptr<LibrarySource> make_saf_tree_source(std::string_view uri);

// libass font setup (spec §5.4): writes a fontconfig file that uses /system/fonts, with its
// cache under `cache_dir`, and points FONTCONFIG_FILE at it. Before mpv_initialize.
void configure_fonts(const std::string& cache_dir);

} // namespace mpvx::platform::android
