// Android FilePicker backend (docs/android-port-spec.md §6.3): the Storage Access Framework.
// Files: ACTION_OPEN_DOCUMENT; folders: ACTION_OPEN_DOCUMENT_TREE. MpvxActivity starts the
// picker on its UI thread and reports the result through nativeOnPickerResult; the calling
// worker thread blocks here, as on desktop. Results are content:// URIs with a persisted read
// grant, so they stay openable after a restart (library roots, watch history).
#include "android_platform.hpp"
#include "jni_bridge.hpp"

#include "mpvx/file_dialog.hpp"

#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>

namespace mpvx {

namespace {

struct Pending {
    bool done{false};
    std::optional<std::string> uri; // nullopt: cancelled
};

std::mutex g_mutex;
std::condition_variable g_cv;
std::map<int, Pending> g_pending;
int g_next_id = 1;

} // namespace

DialogResult run_file_dialog_blocking(const DialogRequest& request, std::stop_token stop) {
    namespace jni = platform::android::jni;
    JNIEnv* env = jni::env();
    if (env == nullptr || jni::activity() == nullptr) return DialogResult{.status = DialogStatus::Unavailable, .path = {}};

    int id = 0;
    {
        std::lock_guard lock(g_mutex);
        id = g_next_id++;
        g_pending.emplace(id, Pending{});
    }

    const auto mimes = picker_mime_types(request);
    jclass string_cls = env->FindClass("java/lang/String");
    jobjectArray jmimes = env->NewObjectArray(static_cast<jsize>(mimes.size()), string_cls, nullptr);
    for (std::size_t i = 0; i < mimes.size(); ++i) {
        jstring m = jni::to_jstring(env, mimes[i]);
        env->SetObjectArrayElement(jmimes, static_cast<jsize>(i), m);
        env->DeleteLocalRef(m);
    }
    jstring jtitle = jni::to_jstring(env, request.title);
    jni::call_void("openDocument", "(IZ[Ljava/lang/String;Ljava/lang/String;)V", static_cast<jint>(id),
                   static_cast<jboolean>(request.directory ? JNI_TRUE : JNI_FALSE), jmimes, jtitle);
    env->DeleteLocalRef(jtitle);
    env->DeleteLocalRef(jmimes);
    env->DeleteLocalRef(string_cls);

    std::unique_lock lock(g_mutex);
    // A stop request cannot close the system picker; the result is dropped instead.
    while (!g_pending[id].done && !stop.stop_requested()) {
        g_cv.wait_for(lock, std::chrono::milliseconds(100));
    }
    Pending result = std::move(g_pending[id]);
    g_pending.erase(id);
    if (!result.done || !result.uri) return DialogResult{.status = DialogStatus::Cancelled, .path = {}};
    return DialogResult{.status = DialogStatus::Selected, .path = std::move(*result.uri)};
}

} // namespace mpvx

// MpvxActivity.onActivityResult (Java UI thread). `uri` is null when the picker was dismissed.
extern "C" JNIEXPORT void JNICALL Java_dev_mpvx_android_MpvxActivity_nativeOnPickerResult(JNIEnv* env, jobject /*self*/,
                                                                                          jint id, jstring uri) {
    namespace jni = mpvx::platform::android::jni;
    {
        std::lock_guard lock(mpvx::g_mutex);
        auto it = mpvx::g_pending.find(static_cast<int>(id));
        if (it == mpvx::g_pending.end()) return; // the caller gave up (stop requested)
        it->second.done = true;
        if (uri != nullptr) it->second.uri = jni::to_string(env, uri);
    }
    mpvx::g_cv.notify_all();
}
