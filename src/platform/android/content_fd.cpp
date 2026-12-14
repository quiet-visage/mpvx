// content:// reads outside mpv (docs/android-port-spec.md §6.2): the library's cover probes and
// header reads go through a file descriptor from ContentResolver.openFileDescriptor. mpv opens
// content:// URIs itself, with FFmpeg's "content" protocol (entry.cpp sets its app context).
#include "android_platform.hpp"
#include "jni_bridge.hpp"

namespace mpvx::platform::android {

int open_content_fd(std::string_view uri) {
    JNIEnv* env = jni::env();
    if (env == nullptr) return -1;
    jstring juri = jni::to_jstring(env, uri);
    const int fd = jni::call_int("openFd", "(Ljava/lang/String;)I", juri);
    env->DeleteLocalRef(juri);
    return fd;
}

} // namespace mpvx::platform::android
