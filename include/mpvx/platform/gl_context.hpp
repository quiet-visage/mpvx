#pragma once
// Port: a private OpenGL (ES) context that shares objects with the UI toolkit's context
// (docs/android-port-spec.md §5.3.1). GlVideoRenderer renders mpv in it, so mpv's GL state
// changes never reach Slint's renderer, which caches GL state.
// android: EGL (src/platform/android/gl_context_egl.cpp). linux: added with the desktop GL switch-over.

#include <concepts>
#include <memory>

namespace mpvx::platform {

template <class T>
concept GlContextPort = requires(T& t, const char* name) {
    { t.create_shared_with_current() } -> std::same_as<bool>;
    { t.make_current() } -> std::same_as<bool>;
    { t.restore() } -> std::same_as<void>;
    { t.destroy() } -> std::same_as<void>;
    { T::get_proc_address(name) } -> std::same_as<void*>;
};

class GlContext final {
public:
    GlContext();
    ~GlContext();
    GlContext(const GlContext&) = delete;
    GlContext& operator=(const GlContext&) = delete;

    // Creates the private context, sharing objects with the context current on this thread.
    bool create_shared_with_current();
    // Makes the private context current, remembering the previous binding for restore().
    bool make_current();
    // Rebinds the context that was current before make_current().
    void restore();
    void destroy();
    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] static void* get_proc_address(const char* name);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mpvx::platform
