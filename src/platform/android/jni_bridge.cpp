// JNI bridge to MpvxActivity (docs/android-port-spec.md §5.1). See jni_bridge.hpp.
#include "jni_bridge.hpp"

#include <android/log.h>
#include <pthread.h>

#include <atomic>
#include <cstdarg>
#include <mutex>

namespace mpvx::platform::android::jni {

namespace {

std::atomic<JavaVM*> g_vm{nullptr};
std::mutex g_activity_mutex;
jobject g_activity{nullptr}; // global ref
pthread_key_t g_detach_key;
pthread_once_t g_key_once = PTHREAD_ONCE_INIT;

void detach_thread(void* /*unused*/) {
    if (JavaVM* v = g_vm.load()) v->DetachCurrentThread();
}

void make_key() { pthread_key_create(&g_detach_key, &detach_thread); }

jmethodID method(JNIEnv* e, jobject obj, const char* name, const char* sig) {
    jclass cls = e->GetObjectClass(obj);
    jmethodID id = e->GetMethodID(cls, name, sig);
    e->DeleteLocalRef(cls);
    if (id == nullptr) {
        check_exception(e, name);
        __android_log_print(ANDROID_LOG_ERROR, "mpvx", "JNI: MpvxActivity.%s%s not found", name, sig);
    }
    return id;
}

// Local ref to the activity for the duration of a call (the global ref may be replaced).
struct ActivityRef {
    JNIEnv* e{nullptr};
    jobject obj{nullptr};
    ActivityRef() : e(env()) {
        if (e == nullptr) return;
        std::lock_guard lock(g_activity_mutex);
        if (g_activity != nullptr) obj = e->NewLocalRef(g_activity);
    }
    ~ActivityRef() {
        if (e != nullptr && obj != nullptr) e->DeleteLocalRef(obj);
    }
    explicit operator bool() const { return e != nullptr && obj != nullptr; }
};

} // namespace

void set_vm(JavaVM* v) { g_vm.store(v); }
JavaVM* vm() noexcept { return g_vm.load(); }

JNIEnv* env() {
    JavaVM* v = g_vm.load();
    if (v == nullptr) return nullptr;
    JNIEnv* e = nullptr;
    if (v->GetEnv(reinterpret_cast<void**>(&e), JNI_VERSION_1_6) == JNI_OK) return e;
    if (v->AttachCurrentThread(&e, nullptr) != JNI_OK) return nullptr;
    pthread_once(&g_key_once, &make_key);
    pthread_setspecific(g_detach_key, reinterpret_cast<void*>(1)); // detach at thread exit
    return e;
}

void set_activity(JNIEnv* e, jobject activity) {
    std::lock_guard lock(g_activity_mutex);
    if (g_activity != nullptr) e->DeleteGlobalRef(g_activity);
    g_activity = activity != nullptr ? e->NewGlobalRef(activity) : nullptr;
}

jobject activity() noexcept {
    std::lock_guard lock(g_activity_mutex);
    return g_activity;
}

std::string to_string(JNIEnv* e, jstring s) {
    if (e == nullptr || s == nullptr) return {};
    const char* chars = e->GetStringUTFChars(s, nullptr);
    std::string out = chars != nullptr ? chars : "";
    if (chars != nullptr) e->ReleaseStringUTFChars(s, chars);
    return out;
}

jstring to_jstring(JNIEnv* e, std::string_view s) {
    // NewStringUTF wants modified UTF-8; paths and URIs from the app are plain UTF-8 without
    // NUL or supplementary characters in practice. A failure yields null (checked by callers).
    const std::string tmp(s);
    return e->NewStringUTF(tmp.c_str());
}

bool check_exception(JNIEnv* e, const char* what) {
    if (e == nullptr || !e->ExceptionCheck()) return false;
    __android_log_print(ANDROID_LOG_ERROR, "mpvx", "JNI: exception in %s", what);
    e->ExceptionDescribe();
    e->ExceptionClear();
    return true;
}

void call_void(const char* name, const char* sig, ...) {
    ActivityRef a;
    if (!a) return;
    jmethodID id = method(a.e, a.obj, name, sig);
    if (id == nullptr) return;
    va_list args;
    va_start(args, sig);
    a.e->CallVoidMethodV(a.obj, id, args);
    va_end(args);
    check_exception(a.e, name);
}

bool call_bool(const char* name, const char* sig, ...) {
    ActivityRef a;
    if (!a) return false;
    jmethodID id = method(a.e, a.obj, name, sig);
    if (id == nullptr) return false;
    va_list args;
    va_start(args, sig);
    const jboolean r = a.e->CallBooleanMethodV(a.obj, id, args);
    va_end(args);
    return !check_exception(a.e, name) && r == JNI_TRUE;
}

int call_int(const char* name, const char* sig, ...) {
    ActivityRef a;
    if (!a) return -1;
    jmethodID id = method(a.e, a.obj, name, sig);
    if (id == nullptr) return -1;
    va_list args;
    va_start(args, sig);
    const jint r = a.e->CallIntMethodV(a.obj, id, args);
    va_end(args);
    return check_exception(a.e, name) ? -1 : static_cast<int>(r);
}

std::optional<std::string> call_string(const char* name, const char* sig, ...) {
    ActivityRef a;
    if (!a) return std::nullopt;
    jmethodID id = method(a.e, a.obj, name, sig);
    if (id == nullptr) return std::nullopt;
    va_list args;
    va_start(args, sig);
    auto r = static_cast<jstring>(a.e->CallObjectMethodV(a.obj, id, args));
    va_end(args);
    if (check_exception(a.e, name) || r == nullptr) return std::nullopt;
    std::string out = to_string(a.e, r);
    a.e->DeleteLocalRef(r);
    return out;
}

std::vector<std::string> call_string_array(const char* name, const char* sig, ...) {
    std::vector<std::string> out;
    ActivityRef a;
    if (!a) return out;
    jmethodID id = method(a.e, a.obj, name, sig);
    if (id == nullptr) return out;
    va_list args;
    va_start(args, sig);
    auto arr = static_cast<jobjectArray>(a.e->CallObjectMethodV(a.obj, id, args));
    va_end(args);
    if (check_exception(a.e, name) || arr == nullptr) return out;
    const jsize n = a.e->GetArrayLength(arr);
    out.reserve(static_cast<std::size_t>(n));
    for (jsize i = 0; i < n; ++i) {
        auto s = static_cast<jstring>(a.e->GetObjectArrayElement(arr, i));
        out.push_back(to_string(a.e, s));
        if (s != nullptr) a.e->DeleteLocalRef(s);
    }
    a.e->DeleteLocalRef(arr);
    return out;
}

} // namespace mpvx::platform::android::jni
