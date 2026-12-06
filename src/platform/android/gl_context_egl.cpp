// Android GlContext backend: an EGL context sharing objects with Slint's (docs/android-port-spec.md
// §5.3.1). Surfaceless (EGL_KHR_surfaceless_context): mpv only renders into an FBO.
#include "android_platform.hpp"

#include "mpvx/platform/gl_context.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <cstdio>
#include <cstring>

namespace mpvx::platform {

struct GlContext::Impl {
    EGLDisplay display{EGL_NO_DISPLAY};
    EGLContext context{EGL_NO_CONTEXT};
    // Binding saved by make_current().
    EGLDisplay prev_display{EGL_NO_DISPLAY};
    EGLContext prev_context{EGL_NO_CONTEXT};
    EGLSurface prev_draw{EGL_NO_SURFACE};
    EGLSurface prev_read{EGL_NO_SURFACE};
};

GlContext::GlContext() : impl_(std::make_unique<Impl>()) {}
GlContext::~GlContext() { destroy(); }

bool GlContext::create_shared_with_current() {
    destroy();
    const EGLDisplay display = eglGetCurrentDisplay();
    const EGLContext share = eglGetCurrentContext();
    if (display == EGL_NO_DISPLAY || share == EGL_NO_CONTEXT) {
        std::fprintf(stderr, "[mpvx] GlContext: no current EGL context to share with\n");
        return false;
    }
    const char* exts = eglQueryString(display, EGL_EXTENSIONS);
    if (exts == nullptr || std::strstr(exts, "EGL_KHR_surfaceless_context") == nullptr) {
        std::fprintf(stderr, "[mpvx] GlContext: EGL_KHR_surfaceless_context missing\n");
        return false;
    }
    EGLint config_id = 0;
    EGLint client_version = 3;
    eglQueryContext(display, share, EGL_CONFIG_ID, &config_id);
    eglQueryContext(display, share, EGL_CONTEXT_CLIENT_VERSION, &client_version);
    const EGLint config_attribs[] = {EGL_CONFIG_ID, config_id, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint n = 0;
    if (eglChooseConfig(display, config_attribs, &config, 1, &n) != EGL_TRUE || n != 1) {
        std::fprintf(stderr, "[mpvx] GlContext: eglChooseConfig failed (0x%x)\n", eglGetError());
        return false;
    }
    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, client_version, EGL_NONE};
    const EGLContext ctx = eglCreateContext(display, config, share, ctx_attribs);
    if (ctx == EGL_NO_CONTEXT) {
        std::fprintf(stderr, "[mpvx] GlContext: eglCreateContext failed (0x%x)\n", eglGetError());
        return false;
    }
    impl_->display = display;
    impl_->context = ctx;
    std::printf("[mpvx] GlContext: shared GLES %d context created\n", client_version);
    return true;
}

bool GlContext::make_current() {
    if (impl_->context == EGL_NO_CONTEXT) return false;
    impl_->prev_display = eglGetCurrentDisplay();
    impl_->prev_context = eglGetCurrentContext();
    impl_->prev_draw = eglGetCurrentSurface(EGL_DRAW);
    impl_->prev_read = eglGetCurrentSurface(EGL_READ);
    return eglMakeCurrent(impl_->display, EGL_NO_SURFACE, EGL_NO_SURFACE, impl_->context) == EGL_TRUE;
}

void GlContext::restore() {
    if (impl_->prev_display == EGL_NO_DISPLAY) {
        eglMakeCurrent(impl_->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        return;
    }
    eglMakeCurrent(impl_->prev_display, impl_->prev_draw, impl_->prev_read, impl_->prev_context);
    impl_->prev_display = EGL_NO_DISPLAY;
}

void GlContext::destroy() {
    if (impl_ && impl_->context != EGL_NO_CONTEXT) {
        if (eglGetCurrentContext() == impl_->context) {
            eglMakeCurrent(impl_->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        eglDestroyContext(impl_->display, impl_->context);
        impl_->context = EGL_NO_CONTEXT;
    }
}

bool GlContext::valid() const noexcept { return impl_->context != EGL_NO_CONTEXT; }

void* GlContext::get_proc_address(const char* name) {
    return reinterpret_cast<void*>(eglGetProcAddress(name));
}

static_assert(GlContextPort<GlContext>);

} // namespace mpvx::platform
