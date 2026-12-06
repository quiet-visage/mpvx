// Android UrlOpener backend (docs/android-port-spec.md §3.3). Phase 1 logs the request; Phase 2
// forwards it to MpvxActivity as Intent.ACTION_VIEW over JNI.
#include "android_platform.hpp"

#include "mpvx/platform/url_opener.hpp"

#include <android/log.h>

#include <string>

namespace mpvx::platform {

bool UrlOpener::open(std::string_view target) {
    const std::string t(target);
    __android_log_print(ANDROID_LOG_INFO, "mpvx", "UrlOpener: not wired yet (Phase 2), ignoring %s", t.c_str());
    return false;
}

void UrlOpener::reap() {}

static_assert(UrlOpenerPort<UrlOpener>);

} // namespace mpvx::platform
