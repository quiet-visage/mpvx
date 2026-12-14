// VideoOutput over the GL renderer (Android; spec §5.3.1, §5.3.4). See video_output.hpp.
#include "app/video_output.hpp"

#include "mpvx/gl_renderer.hpp"

#include <mpv/client.h>

#include <chrono>
#include <print>
#include <string>
#include <utility>
#include <vector>

namespace mpvx::app {

namespace {

// When no GL render context appears (renderer without GL, context creation failed), files
// still open after this long, without video, instead of never.
constexpr auto kReadyTimeout = std::chrono::seconds(3);

std::string mpv_string(mpv_handle* mpv, const char* name) {
    char* v = mpv_get_property_string(mpv, name);
    std::string out = v != nullptr ? v : "";
    mpv_free(v);
    return out;
}

} // namespace

struct VideoOutput::Impl {
    mpv_handle* mpv{nullptr};
    std::unique_ptr<mpvx::GlVideoRenderer> renderer;
    bool ready{false};                         // GUI thread
    std::vector<std::function<void()>> queued; // GUI thread: when_ready() callers before ready
    std::string saved_vid;                     // GUI thread: video track released with the surface
    slint::Timer ready_timeout;

    void run_queued() {
        auto fns = std::exchange(queued, {});
        for (auto& fn : fns) {
            if (fn) fn();
        }
    }
};

std::shared_ptr<VideoOutput> VideoOutput::create(mpv_handle* mpv, slint::ComponentWeakHandle<MainWindow> ui) {
    std::shared_ptr<VideoOutput> self(new VideoOutput(std::make_unique<Impl>()));
    Impl& impl = *self->impl_;
    impl.mpv = mpv;
    impl.renderer = std::make_unique<mpvx::GlVideoRenderer>(
        mpv,
        [ui](slint::Image image) {
            if (auto w = ui.lock()) (*w)->set_video_frame(std::move(image));
        },
        [ui] {
            if (auto w = ui.lock()) (*w)->window().request_redraw();
        });
    // has-video follows rendered frames, as on the software path. The callback runs inside the
    // window's paint, so the property change is posted.
    impl.renderer->set_frame_callback([ui] {
        auto w = ui.lock();
        if (!w || (*w)->get_has_video()) return;
        slint::invoke_from_event_loop([ui] {
            if (auto w2 = ui.lock()) (*w2)->set_has_video(true);
        });
    });

    std::weak_ptr<VideoOutput> weak = self;
    // Freeing the render context (app backgrounded, surface destroyed) makes mpv deselect the
    // video track; the ready callback selects it again once a new context exists (§5.3.4).
    impl.renderer->set_lost_callback([weak] {
        auto s = weak.lock();
        if (!s) return;
        s->impl_->saved_vid = mpv_string(s->impl_->mpv, "vid");
        std::println("[mpvx] GL surface lost: video track '{}' released", s->impl_->saved_vid);
    });
    impl.renderer->set_ready_callback([weak] {
        auto s = weak.lock();
        if (!s) return;
        Impl& i = *s->impl_;
        if (!i.ready) {
            i.ready = true;
            i.ready_timeout.stop();
            i.run_queued();
            return;
        }
        if (!i.saved_vid.empty() && i.saved_vid != "no") {
            std::println("[mpvx] render context recreated: selecting video track {} again", i.saved_vid);
            const char* vid = i.saved_vid.c_str(); // mpv copies the value before returning
            (void)mpv_set_property_async(i.mpv, 0, "vid", MPV_FORMAT_STRING, &vid);
        }
    });

    if (auto w = ui.lock()) {
        if (auto res = impl.renderer->attach((*w)->window()); !res) {
            std::println(stderr, "[mpvx] GL video renderer unavailable: {}; playing without video", res.error().message);
            impl.ready = true;
        }
    }
    return self;
}

VideoOutput::VideoOutput(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
VideoOutput::~VideoOutput() = default;

void VideoOutput::set_target_size(int width, int height) { impl_->renderer->set_target_size(width, height); }

void VideoOutput::request_redraw() noexcept { impl_->renderer->render_latest(); }

void VideoOutput::suspend_output() noexcept { impl_->renderer->set_output_enabled(false); }

void VideoOutput::resume_output(ResumeFrom from) noexcept {
    impl_->renderer->set_output_enabled(true, from == ResumeFrom::Latest);
}

void VideoOutput::set_frame_cap(bool /*enabled*/) noexcept {}
void VideoOutput::set_handoff_paused(bool /*paused*/) noexcept {}
std::optional<VideoOutput::FrameBuffer> VideoOutput::latest_frame() const { return std::nullopt; }

void VideoOutput::when_ready(std::function<void()> fn) {
    Impl& i = *impl_;
    if (i.ready) {
        if (fn) fn();
        return;
    }
    i.queued.push_back(std::move(fn));
    if (!i.ready_timeout.running()) {
        // The timer lives in Impl, which outlives it (stopped in shutdown()).
        i.ready_timeout.start(slint::TimerMode::SingleShot, kReadyTimeout, [&i] {
            if (i.ready) return;
            std::println(stderr, "[mpvx] no GL render context after {} s; opening without video", kReadyTimeout.count());
            i.ready = true;
            i.run_queued();
        });
    }
}

VideoOutput::Stats VideoOutput::stats() const {
    return Stats{.frames_rendered = impl_->renderer->frames_rendered(), .buffer_allocations = 0};
}

void VideoOutput::shutdown() {
    impl_->ready_timeout.stop();
    impl_->queued.clear();
    impl_->renderer->shutdown();
}

} // namespace mpvx::app
