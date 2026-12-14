#pragma once
// JNI bridge to MpvxActivity (docs/android-port-spec.md §5.1). Rules:
// - every thread gets its JNIEnv through env(), which attaches it once and detaches it when the
//   thread exits;
// - only global references are kept across calls;
// - Java -> native callbacks (Java_dev_mpvx_android_MpvxActivity_*) hop to the Slint loop
//   before touching app state; native -> Java calls that touch views are posted to the UI
//   thread on the Kotlin side.
#if !defined(__ANDROID__)
#error "src/platform/android is only compiled for Android"
#endif

#include <jni.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::platform::android::jni {

void set_vm(JavaVM* vm);
[[nodiscard]] JavaVM* vm() noexcept;

// This thread's JNIEnv, attaching the thread on first use. Null without a JavaVM.
[[nodiscard]] JNIEnv* env();

// The current MpvxActivity instance (a global ref), replaced when a new activity starts.
void set_activity(JNIEnv* env, jobject activity);
[[nodiscard]] jobject activity() noexcept;

[[nodiscard]] std::string to_string(JNIEnv* env, jstring s);
[[nodiscard]] jstring to_jstring(JNIEnv* env, std::string_view s);

// Calls an instance method of MpvxActivity. On a pending Java exception: logs it, clears it,
// and returns the fallback. Safe from any thread.
void call_void(const char* name, const char* sig, ...);
[[nodiscard]] bool call_bool(const char* name, const char* sig, ...);
[[nodiscard]] int call_int(const char* name, const char* sig, ...);
[[nodiscard]] std::optional<std::string> call_string(const char* name, const char* sig, ...);
[[nodiscard]] std::vector<std::string> call_string_array(const char* name, const char* sig, ...);

// Logs and clears a pending exception. True if there was one.
bool check_exception(JNIEnv* env, const char* what);

} // namespace mpvx::platform::android::jni
