// Android UrlOpener backend (docs/android-port-spec.md §3.3): Intent.ACTION_VIEW, started by
// MpvxActivity on its UI thread.
#include "android_platform.hpp"
#include "jni_bridge.hpp"

#include "mpvx/platform/url_opener.hpp"

namespace mpvx::platform {

bool UrlOpener::open(std::string_view target) {
    namespace jni = android::jni;
    JNIEnv* env = jni::env();
    if (env == nullptr) return false;
    jstring j = jni::to_jstring(env, target);
    const bool ok = jni::call_bool("openUrl", "(Ljava/lang/String;)Z", j);
    env->DeleteLocalRef(j);
    return ok;
}

void UrlOpener::reap() {}

static_assert(UrlOpenerPort<UrlOpener>);

} // namespace mpvx::platform
