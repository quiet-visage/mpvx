// Android test binary only: Slint's runtime library (libslint_cpp.so) references the app entry
// slint_main(), which its android_main calls. The test binary is started from `adb shell`, never
// by NativeActivity, so the entry is empty; Catch2 provides main().
#include "platform/android/android_platform.hpp"

#include <cstdlib>
#include <filesystem>

extern "C" void slint_main() {}

namespace {

// The activity normally hands the app directories over (entry.cpp). The test process has no
// activity, so the directories go under $TMPDIR (task android:test sets it), like an app's.
const bool g_dirs_set = [] {
    const char* tmp = std::getenv("TMPDIR");
    const std::filesystem::path base = std::filesystem::path(tmp != nullptr ? tmp : "/data/local/tmp") / "app";
    mpvx::platform::AppDirs dirs;
    dirs.config = base / "files/config";
    dirs.state = base / "files/state";
    dirs.data = base / "files/data";
    dirs.cache = base / "cache";
    dirs.bulk = base / "external/bulk";
    dirs.user_import = base / "external/import";
    dirs.default_library_roots = {dirs.user_import.string()};
    mpvx::platform::android::set_app_dirs(std::move(dirs));
    return true;
}();

} // namespace
