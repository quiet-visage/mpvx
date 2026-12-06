#pragma once
// Android backend internals shared by src/platform/android/*.cpp. Never included by portable code.
#if !defined(__ANDROID__)
#error "src/platform/android is only compiled for Android"
#endif

#include "mpvx/platform/paths.hpp"

#include <string>

namespace mpvx::platform::android {

// Called once by the entry point, before anything reads platform::Paths.
void set_app_dirs(AppDirs dirs);

// Redirects fds 1 and 2 into logcat (tag "mpvx"; stderr lines at WARN). Idempotent.
void start_logcat_pipe();

// Reads system property `debug.mpvx.<name>` (set with `task android:prop`). Empty if unset.
[[nodiscard]] std::string debug_prop(const char* name);

} // namespace mpvx::platform::android
