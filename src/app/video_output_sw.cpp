// VideoOutput over the software renderer (desktop; spec §5.3.1). See video_output.hpp.
#include "app/video_output.hpp"

#include "mpvx/renderer.hpp"

#include <atomic>
#include <print>

namespace mpvx::app {

struct VideoOutput::Impl {
    mpvx::VideoRenderer renderer;
    bool ready{false};
};

std::shared_ptr<VideoOutput> VideoOutput::create(mpv_handle* mpv, slint::ComponentWeakHandle<MainWindow> ui) {
    std::shared_ptr<VideoOutput> self(new VideoOutput(std::make_unique<Impl>()));
    auto& r = self->impl_->renderer;
    if (auto res = r.initialize(mpv, 1280, 720); !res) {
        std::println(stderr, "[mpvx] video renderer unavailable: {}", res.error().message);
        return self;
    }
    self->impl_->ready = true;
    // Coalesced: at most one frame in flight to the GUI thread, so a slow paint never queues
    // frames behind it.
    auto frame_in_flight = std::make_shared<std::atomic<bool>>(false);
    r.set_frame_callback([ui, frame_in_flight](const mpvx::VideoRenderer::FrameBuffer& buffer) {
        if (frame_in_flight->exchange(true, std::memory_order_acq_rel)) return;
        slint::invoke_from_event_loop([ui, frame_in_flight, buffer]() {
            frame_in_flight->store(false, std::memory_order_release);
            if (auto w = ui.lock()) {
                (*w)->set_video_frame(slint::Image(buffer));
                (*w)->set_has_video(true);
            }
        });
    });
    return self;
}

VideoOutput::VideoOutput(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
VideoOutput::~VideoOutput() = default;

void VideoOutput::set_target_size(int width, int height) { impl_->renderer.set_target_size(width, height); }
void VideoOutput::request_redraw() noexcept { impl_->renderer.request_redraw(); }
void VideoOutput::suspend_output() noexcept { impl_->renderer.suspend_output(); }
void VideoOutput::resume_output(ResumeFrom from) noexcept {
    impl_->renderer.resume_output(from == ResumeFrom::NextFrame ? mpvx::VideoRenderer::ResumeFrom::NextFrame
                                                                : mpvx::VideoRenderer::ResumeFrom::Latest);
}
void VideoOutput::set_frame_cap(bool enabled) noexcept { impl_->renderer.set_frame_cap(enabled); }
void VideoOutput::set_handoff_paused(bool paused) noexcept { impl_->renderer.set_handoff_paused(paused); }
std::optional<VideoOutput::FrameBuffer> VideoOutput::latest_frame() const { return impl_->renderer.latest_frame(); }

void VideoOutput::when_ready(std::function<void()> fn) {
    // The software path has its render context as soon as initialize() succeeded. Without one,
    // mpv falls back to no video output; the file still plays (audio), as before the split.
    if (fn) fn();
}

VideoOutput::Stats VideoOutput::stats() const {
    const auto s = impl_->renderer.stats();
    return Stats{.frames_rendered = s.frames_rendered, .buffer_allocations = s.buffer_allocations};
}

void VideoOutput::shutdown() { impl_->renderer.shutdown(); }

} // namespace mpvx::app
