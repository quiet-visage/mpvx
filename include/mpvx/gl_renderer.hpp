#pragma once
// GPU video path (docs/android-port-spec.md §5.3.1): mpv's OpenGL render API draws into a texture
// that Slint shows as a borrowed GL texture, so decoded frames never round-trip through the CPU.
//
// Threading: every member except notify-style internals runs on the Slint GUI thread. mpv renders
// inside Slint's rendering notifier, in a private context that shares objects with Slint's
// (platform::GlContext), so mpv's GL state changes stay out of Slint's renderer.

#include "mpvx/core.hpp"

#include <slint.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

struct mpv_handle;
struct mpv_render_context;

namespace mpvx {

class GlVideoRenderer {
public:
    // Receives the image to show (empty after teardown). Called on the GUI thread whenever the
    // video texture is created, resized or released.
    using ImageCallback = std::function<void(slint::Image)>;
    // Asks the window for a new frame. Called on the GUI thread.
    using RedrawCallback = std::function<void()>;
    // Called on the GUI thread each time mpv's render context has been created: on the first
    // frame the window draws and again after the GL surface was lost (app backgrounded).
    // mpv's vo=libmpv can only start video once a render context exists.
    using ReadyCallback = std::function<void()>;

    struct Stats {
        uint64_t frames_rendered{0};
        uint64_t contexts_created{0}; // mpv render contexts; > 1 means the surface was recreated
        // Frame timing on the GUI thread. The max_* values cover the time since the previous
        // stats() call.
        uint64_t long_gaps{0};       // gaps of more than 25 ms between two rendered video frames
        uint32_t max_gap_us{0};      // longest gap between two rendered video frames
        uint32_t max_mpv_us{0};      // longest mpv_render_context_render() call
        uint32_t max_ui_us{0};       // longest BeforeRendering -> AfterRendering span (Slint's paint)
        uint32_t avg_mpv_us{0};      // mean mpv_render_context_render() time since the start
    };

    GlVideoRenderer(mpv_handle* mpv, ImageCallback on_image, RedrawCallback request_redraw);
    ~GlVideoRenderer();
    GlVideoRenderer(const GlVideoRenderer&) = delete;
    GlVideoRenderer& operator=(const GlVideoRenderer&) = delete;

    // Installs the rendering notifier on `window`. Fails if the window does not render with
    // OpenGL (ES) or already has a notifier (Slint allows one per window).
    [[nodiscard]] Result<void> attach(const slint::Window& window);

    // Texture size in physical pixels, clamped like the software path (clamp_render_target).
    void set_target_size(int width, int height);

    // Frees GL resources on the next teardown and stops scheduling redraws. Call before the
    // mpv handle is destroyed.
    void shutdown();

    // Re-renders the current frame on the window's next paint, unless output is disabled.
    // Thread-safe.
    void render_latest();

    // While output is disabled, mpv's frames are consumed but not rendered: the texture keeps the
    // last frame (VideoOutput::suspend_output(), spec §5.3.1). Enabling it with `render_latest`
    // renders the current frame at once; without it, the next frame mpv produces is the first.
    // Thread-safe.
    void set_output_enabled(bool enabled, bool render_latest = false);

    // Called on the GUI thread, from inside the window's paint, after each frame mpv rendered.
    // It must not change Slint properties directly (post them with invoke_from_event_loop).
    void set_frame_callback(std::function<void()> on_frame);

    void set_ready_callback(ReadyCallback on_ready);
    // Called on the GUI thread just before mpv's render context is freed (GL surface lost, or
    // shutdown()). Freeing it stops mpv's video output, and mpv deselects the video track.
    void set_lost_callback(ReadyCallback on_lost);

    [[nodiscard]] Stats stats() noexcept;
    [[nodiscard]] uint64_t frames_rendered() const noexcept;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace mpvx
