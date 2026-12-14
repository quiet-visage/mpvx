#include "mpvx/gl_renderer.hpp"

#include "mpvx/platform/gl_context.hpp"
#include "mpvx/renderer.hpp"

#include <mpv/render.h>
#include <mpv/render_gl.h>

#include <algorithm>
#include <chrono>
#include <utility>
#include <cstdio>
#include <format>
#include <print>

namespace mpvx {

namespace {

// The few GL (ES 3) entry points used here, resolved through the platform context so this file
// needs no GL headers. Values from the Khronos registry.
using GLuint = unsigned int;
using GLint = int;
using GLenum = unsigned int;
using GLsizei = int;
using GLbitfield = unsigned int;
using GLuint64 = unsigned long long;
using GLsync = struct GLsyncOpaque*;

constexpr GLenum kTexture2D = 0x0DE1;
constexpr GLenum kRgba = 0x1908;
constexpr GLenum kRgba8 = 0x8058;
constexpr GLenum kUnsignedByte = 0x1401;
constexpr GLenum kTextureMinFilter = 0x2801;
constexpr GLenum kTextureMagFilter = 0x2800;
constexpr GLenum kTextureWrapS = 0x2802;
constexpr GLenum kTextureWrapT = 0x2803;
constexpr GLint kLinear = 0x2601;
constexpr GLint kClampToEdge = 0x812F;
constexpr GLenum kFramebuffer = 0x8D40;
constexpr GLenum kColorAttachment0 = 0x8CE0;
constexpr GLenum kFramebufferComplete = 0x8CD5;
constexpr GLenum kSyncGpuCommandsComplete = 0x9117;
constexpr GLuint64 kTimeoutIgnored = 0xFFFFFFFFFFFFFFFFull;

struct GlFns {
    void (*GenTextures)(GLsizei, GLuint*){};
    void (*DeleteTextures)(GLsizei, const GLuint*){};
    void (*BindTexture)(GLenum, GLuint){};
    void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*){};
    void (*TexParameteri)(GLenum, GLenum, GLint){};
    void (*GenFramebuffers)(GLsizei, GLuint*){};
    void (*DeleteFramebuffers)(GLsizei, const GLuint*){};
    void (*BindFramebuffer)(GLenum, GLuint){};
    void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint){};
    GLenum (*CheckFramebufferStatus)(GLenum){};
    void (*GetIntegerv)(GLenum, GLint*){};
    void (*Flush)(){};
    GLsync (*FenceSync)(GLenum, GLbitfield){};
    void (*WaitSync)(GLsync, GLbitfield, GLuint64){};
    void (*DeleteSync)(GLsync){};

    template <class F>
    static bool load(F& fn, const char* name) {
        fn = reinterpret_cast<F>(platform::GlContext::get_proc_address(name));
        return fn != nullptr;
    }

    bool load_all() {
        return load(GenTextures, "glGenTextures") && load(DeleteTextures, "glDeleteTextures") &&
               load(BindTexture, "glBindTexture") && load(TexImage2D, "glTexImage2D") &&
               load(TexParameteri, "glTexParameteri") && load(GenFramebuffers, "glGenFramebuffers") &&
               load(DeleteFramebuffers, "glDeleteFramebuffers") && load(BindFramebuffer, "glBindFramebuffer") &&
               load(FramebufferTexture2D, "glFramebufferTexture2D") &&
               load(CheckFramebufferStatus, "glCheckFramebufferStatus") && load(GetIntegerv, "glGetIntegerv") &&
               load(Flush, "glFlush") && load(FenceSync, "glFenceSync") && load(WaitSync, "glWaitSync") &&
               load(DeleteSync, "glDeleteSync");
    }
};

constexpr uint64_t pack(int w, int h) noexcept {
    return (static_cast<uint64_t>(static_cast<uint32_t>(w)) << 32) | static_cast<uint32_t>(h);
}

} // namespace

struct GlVideoRenderer::Impl {
    mpv_handle* mpv{nullptr};
    ImageCallback on_image;
    RedrawCallback request_redraw;
    ReadyCallback on_ready;
    ReadyCallback on_lost;
    std::function<void()> on_frame;
    std::weak_ptr<Impl> self;

    platform::GlContext gl; // private context; every mpv and FBO call runs with it current
    GlFns fn;
    mpv_render_context* ctx{nullptr};
    GLuint texture{0};
    GLuint fbo{0};
    int tex_w{0};
    int tex_h{0};
    bool rendered_this_frame{false};

    std::atomic<uint64_t> target{pack(1280, 720)};
    std::atomic<bool> alive{true};
    std::atomic<bool> redraw_scheduled{false};
    std::atomic<bool> output_enabled{true};
    std::atomic<bool> force_render{false};
    std::atomic<uint64_t> frames_rendered{0};
    // Frame timing (GUI thread writes; stats() reads from the GUI thread too).
    std::chrono::steady_clock::time_point last_frame{};
    std::chrono::steady_clock::time_point paint_start{};
    uint64_t long_gaps = 0;
    uint64_t mpv_us_total = 0;
    uint32_t max_gap_us = 0, max_mpv_us = 0, max_ui_us = 0;
    std::atomic<uint64_t> contexts_created{0};

    static void* mpv_get_proc_address(void* /*ctx*/, const char* name) {
        return platform::GlContext::get_proc_address(name);
    }

    // mpv thread: coalesce into one redraw request on the GUI thread.
    static void on_mpv_update(void* data) {
        auto* impl = static_cast<Impl*>(data);
        if (impl->redraw_scheduled.exchange(true)) return;
        slint::invoke_from_event_loop([weak = impl->self] {
            if (auto s = weak.lock()) {
                s->redraw_scheduled.store(false);
                if (s->alive.load() && s->request_redraw) s->request_redraw();
            }
        });
    }

    void setup() {
        if (!alive.load() || ctx != nullptr) return;
        if (!gl.create_shared_with_current()) {
            std::println(stderr, "[mpvx] GlVideoRenderer: no GL context sharing objects with the window's");
            return;
        }
        if (!fn.load_all()) {
            std::println(stderr, "[mpvx] GlVideoRenderer: missing GL entry points");
            gl.destroy();
            return;
        }
        if (!gl.make_current()) {
            std::println(stderr, "[mpvx] GlVideoRenderer: could not make the private GL context current");
            return;
        }
        mpv_opengl_init_params gl_init{.get_proc_address = &Impl::mpv_get_proc_address, .get_proc_address_ctx = nullptr};
        int advanced = 0;
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(MPV_RENDER_API_TYPE_OPENGL)},
            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_init},
            {MPV_RENDER_PARAM_ADVANCED_CONTROL, &advanced},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        const int rc = mpv_render_context_create(&ctx, mpv, params);
        if (rc < 0) {
            std::println(stderr, "[mpvx] GlVideoRenderer: mpv_render_context_create failed: {}", mpv_error_string(rc));
            ctx = nullptr;
        } else {
            mpv_render_context_set_update_callback(ctx, &Impl::on_mpv_update, this);
            contexts_created.fetch_add(1, std::memory_order_relaxed);
        }
        gl.restore();
        if (ctx != nullptr && on_ready) on_ready();
    }

    // Private context current.
    bool ensure_target() {
        const uint64_t t = target.load(std::memory_order_relaxed);
        auto [w, h] = clamp_render_target(static_cast<int>(t >> 32), static_cast<int>(t & 0xFFFFFFFFu));
        if (texture != 0 && w == tex_w && h == tex_h) return false;
        release_target();
        fn.GenTextures(1, &texture);
        fn.BindTexture(kTexture2D, texture);
        fn.TexImage2D(kTexture2D, 0, static_cast<GLint>(kRgba8), w, h, 0, kRgba, kUnsignedByte, nullptr);
        fn.TexParameteri(kTexture2D, kTextureMinFilter, kLinear);
        fn.TexParameteri(kTexture2D, kTextureMagFilter, kLinear);
        fn.TexParameteri(kTexture2D, kTextureWrapS, kClampToEdge);
        fn.TexParameteri(kTexture2D, kTextureWrapT, kClampToEdge);
        fn.BindTexture(kTexture2D, 0);
        fn.GenFramebuffers(1, &fbo);
        fn.BindFramebuffer(kFramebuffer, fbo);
        fn.FramebufferTexture2D(kFramebuffer, kColorAttachment0, kTexture2D, texture, 0);
        if (fn.CheckFramebufferStatus(kFramebuffer) != kFramebufferComplete) {
            std::println(stderr, "[mpvx] GlVideoRenderer: incomplete framebuffer {}x{}", w, h);
        }
        fn.BindFramebuffer(kFramebuffer, 0);
        tex_w = w;
        tex_h = h;
        return true;
    }

    // Private context current.
    void release_target() {
        if (fbo != 0) fn.DeleteFramebuffers(1, &fbo);
        if (texture != 0) fn.DeleteTextures(1, &texture);
        fbo = texture = 0;
        tex_w = tex_h = 0;
    }

    void before_rendering() {
        rendered_this_frame = false;
        if (ctx == nullptr || !alive.load()) return;
        if (!gl.make_current()) return;
        const bool resized = ensure_target();
        const uint64_t flags = mpv_render_context_update(ctx);
        // Output disabled: the update flags are consumed, so a frame produced meanwhile (libmpv's
        // clear frame after `stop`) is never drawn later.
        const bool enabled = output_enabled.load(std::memory_order_acquire);
        const bool forced = enabled && force_render.exchange(false, std::memory_order_acq_rel);
        if (enabled && (resized || forced || (flags & MPV_RENDER_UPDATE_FRAME) != 0)) {
            mpv_opengl_fbo target_fbo{.fbo = static_cast<int>(fbo), .w = tex_w, .h = tex_h, .internal_format = 0};
            int flip_y = 0; // texture rows top-down, matching BorrowedOpenGLTextureOrigin::TopLeft
            int block = 0;  // never stall the GUI thread waiting for a frame's display time
            mpv_render_param params[] = {
                {MPV_RENDER_PARAM_OPENGL_FBO, &target_fbo},
                {MPV_RENDER_PARAM_FLIP_Y, &flip_y},
                {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block},
                {MPV_RENDER_PARAM_INVALID, nullptr},
            };
            const auto t0 = std::chrono::steady_clock::now();
            mpv_render_context_render(ctx, params);
            const auto t1 = std::chrono::steady_clock::now();
            const auto us = [](auto d) {
                return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(d).count());
            };
            const uint32_t render_us = us(t1 - t0);
            mpv_us_total += render_us;
            max_mpv_us = std::max(max_mpv_us, render_us);
            if (last_frame != std::chrono::steady_clock::time_point{}) {
                const uint32_t gap = us(t0 - last_frame);
                max_gap_us = std::max(max_gap_us, gap);
                if (gap > 25'000) ++long_gaps;
            }
            last_frame = t0;
            paint_start = t0;
            rendered_this_frame = true;
            frames_rendered.fetch_add(1, std::memory_order_relaxed);
        }
        GLsync sync = rendered_this_frame ? fn.FenceSync(kSyncGpuCommandsComplete, 0) : nullptr;
        fn.Flush();
        gl.restore();
        if (sync != nullptr) {
            // Slint's context waits on the GPU (not the CPU) for mpv's frame before sampling it.
            fn.WaitSync(sync, 0, kTimeoutIgnored);
            fn.DeleteSync(sync);
        }
        if (rendered_this_frame && on_frame) on_frame();
        if (resized && on_image) {
            on_image(slint::Image::create_from_borrowed_gl_2d_rgba_texture(
                texture, slint::Size<uint32_t>{static_cast<uint32_t>(tex_w), static_cast<uint32_t>(tex_h)},
                slint::Image::BorrowedOpenGLTextureOrigin::TopLeft));
        }
    }

    void after_rendering() {
        if (ctx == nullptr || !rendered_this_frame) return;
        mpv_render_context_report_swap(ctx);
        const auto ui = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - paint_start);
        max_ui_us = std::max(max_ui_us, static_cast<uint32_t>(ui.count()));
    }

    // GUI thread. Works without Slint's context: the private context is surfaceless.
    void teardown() {
        if (ctx != nullptr && on_lost) on_lost();
        if (gl.valid() && gl.make_current()) {
            if (ctx != nullptr) {
                mpv_render_context_free(ctx);
                ctx = nullptr;
            }
            release_target();
            gl.restore();
        }
        gl.destroy();
        if (on_image) on_image(slint::Image{});
    }
};

GlVideoRenderer::GlVideoRenderer(mpv_handle* mpv, ImageCallback on_image, RedrawCallback request_redraw)
    : impl_(std::make_shared<Impl>()) {
    impl_->mpv = mpv;
    impl_->on_image = std::move(on_image);
    impl_->request_redraw = std::move(request_redraw);
    impl_->self = impl_;
}

GlVideoRenderer::~GlVideoRenderer() { shutdown(); }

Result<void> GlVideoRenderer::attach(const slint::Window& window) {
    std::weak_ptr<Impl> weak = impl_;
    auto err = window.set_rendering_notifier([weak](slint::RenderingState state, slint::GraphicsAPI api) {
        auto s = weak.lock();
        if (!s) return;
        if (state == slint::RenderingState::RenderingSetup || state == slint::RenderingState::RenderingTeardown) {
            std::println("[mpvx] GL video renderer: {} (graphics API {})",
                         state == slint::RenderingState::RenderingSetup ? "setup" : "teardown", static_cast<int>(api));
        }
        // mpv's OpenGL render API handles both desktop GL and GLES contexts (Android reports GLES).
        if (api != slint::GraphicsAPI::OpenGL && api != slint::GraphicsAPI::OpenGLES) {
            if (state == slint::RenderingState::RenderingSetup) {
                std::println(stderr, "[mpvx] GL video renderer: window renders with a non-GL API ({}); no video",
                             static_cast<int>(api));
            }
            return;
        }
        switch (state) {
            case slint::RenderingState::RenderingSetup: s->setup(); break;
            case slint::RenderingState::BeforeRendering: s->before_rendering(); break;
            case slint::RenderingState::AfterRendering: s->after_rendering(); break;
            case slint::RenderingState::RenderingTeardown: s->teardown(); break;
        }
    });
    if (err) {
        return std::unexpected(PlayerError{-1, *err == slint::SetRenderingNotifierError::Unsupported
                                                   ? "renderer has no OpenGL notifier"
                                                   : "window already has a rendering notifier"});
    }
    return {};
}

void GlVideoRenderer::set_target_size(int width, int height) {
    const uint64_t packed = pack(width, height);
    if (impl_->target.exchange(packed, std::memory_order_relaxed) != packed && impl_->request_redraw) {
        impl_->request_redraw();
    }
}

void GlVideoRenderer::shutdown() {
    if (!impl_ || !impl_->alive.exchange(false)) return;
    impl_->teardown();
}

void GlVideoRenderer::render_latest() {
    if (!impl_->output_enabled.load(std::memory_order_acquire)) return;
    impl_->force_render.store(true, std::memory_order_release);
    // request_redraw talks to the window: always from the GUI thread.
    slint::invoke_from_event_loop([weak = std::weak_ptr(impl_)] {
        if (auto s = weak.lock(); s && s->alive.load() && s->request_redraw) s->request_redraw();
    });
}

void GlVideoRenderer::set_output_enabled(bool enabled, bool render_latest_frame) {
    impl_->output_enabled.store(enabled, std::memory_order_release);
    if (enabled && render_latest_frame) render_latest();
}

void GlVideoRenderer::set_frame_callback(std::function<void()> on_frame) { impl_->on_frame = std::move(on_frame); }

void GlVideoRenderer::set_ready_callback(ReadyCallback on_ready) { impl_->on_ready = std::move(on_ready); }

void GlVideoRenderer::set_lost_callback(ReadyCallback on_lost) { impl_->on_lost = std::move(on_lost); }

uint64_t GlVideoRenderer::frames_rendered() const noexcept {
    return impl_->frames_rendered.load(std::memory_order_relaxed);
}

GlVideoRenderer::Stats GlVideoRenderer::stats() noexcept {
    Impl& i = *impl_;
    const uint64_t frames = i.frames_rendered.load(std::memory_order_relaxed);
    Stats s{.frames_rendered = frames,
            .contexts_created = i.contexts_created.load(std::memory_order_relaxed),
            .long_gaps = i.long_gaps,
            .max_gap_us = std::exchange(i.max_gap_us, 0),
            .max_mpv_us = std::exchange(i.max_mpv_us, 0),
            .max_ui_us = std::exchange(i.max_ui_us, 0),
            .avg_mpv_us = frames > 0 ? static_cast<uint32_t>(i.mpv_us_total / frames) : 0};
    return s;
}

} // namespace mpvx
