#pragma once

// The app's video output (docs/android-port-spec.md §5.3.1): one class, two definitions,
// chosen by CMake from the gl_video capability (§3.4).
// - video_output_sw.cpp: mpvx::VideoRenderer (CPU frames handed to the UI as images). Desktop.
// - video_output_gl.cpp: mpvx::GlVideoRenderer (mpv renders into a texture inside Slint's GL
//   context). Android.
// app_run.cpp sees only this interface, so the shared app wiring is identical on both.

#include "app-window.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

struct mpv_handle;

namespace mpvx::app {

class VideoOutput final {
public:
    using FrameBuffer = slint::SharedPixelBuffer<slint::Rgba8Pixel>;
    enum class ResumeFrom : uint8_t { Latest, NextFrame };

    struct Stats {
        uint64_t frames_rendered{0};
        uint64_t buffer_allocations{0}; // software path only
    };

    // GUI thread, after MainWindow::create(). Frames go to `ui`'s video-frame property and set
    // has-video. Never null; a backend that fails to start logs why and shows no video.
    static std::shared_ptr<VideoOutput> create(mpv_handle* mpv, slint::ComponentWeakHandle<MainWindow> ui);

    ~VideoOutput();
    VideoOutput(const VideoOutput&) = delete;
    VideoOutput& operator=(const VideoOutput&) = delete;

    // Everything below is thread-safe unless noted.

    // Render target in physical pixels (clamped, aspect preserved by the caller).
    void set_target_size(int width, int height);
    // Re-renders the current frame (resize while paused, Settings closed).
    void request_redraw() noexcept;
    // Stops showing new frames (before `stop`, so libmpv's clear frame never reaches the UI).
    void suspend_output() noexcept;
    void resume_output(ResumeFrom from = ResumeFrom::Latest) noexcept;
    // Mini player 30 fps cap. Software path only; the GL path renders in the window's own frame.
    void set_frame_cap(bool enabled) noexcept;
    // Settings covers the video: frames are rendered but not handed to the UI. Software path only.
    void set_handoff_paused(bool paused) noexcept;
    // The last rendered frame as CPU pixels (resume stills), or nullopt. The GL path has none.
    [[nodiscard]] std::optional<FrameBuffer> latest_frame() const;
    // GUI thread. Runs `fn` on the GUI thread once mpv can show video: at once on the software
    // path, after the first GL render context exists on the GL path (vo=libmpv needs one before
    // a file with video is loaded).
    void when_ready(std::function<void()> fn);
    [[nodiscard]] Stats stats() const;
    // GUI thread. Before the mpv handle is destroyed.
    void shutdown();

    struct Impl;

private:
    explicit VideoOutput(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace mpvx::app
