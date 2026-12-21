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
    std::string restore_vid;                   // `vid` to select with a new context: the startup option
    bool released{false};                      // GUI thread: vid=no was sent with the lost surface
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

    // Read once, before any request below changes it: usually "auto".
    impl.restore_vid = mpv_string(mpv, "options/vid");
    if (impl.restore_vid.empty()) impl.restore_vid = "auto";

    std::weak_ptr<VideoOutput> weak = self;
    // The surface goes away (app backgrounded, screen locked) and the render context with it
    // (§5.3.4). The video track is switched off first: mpv runs requests in order, so this
    // happens before freeing the context stops the video output. Stopped with the track still
    // selected, mpv counts it as a failed track and ends a file that has no audio ("nothing to
    // play"). vid=no also keeps a file opened meanwhile (background audio) from starting video.
    impl.renderer->set_lost_callback([weak] {
        auto s = weak.lock();
        if (!s) return;
        Impl& i = *s->impl_;
        const char* no = "no";  // mpv copies the value before returning
        (void)mpv_set_property_async(i.mpv, 0, "vid", MPV_FORMAT_STRING, static_cast<void*>(&no));
        i.released = true;
        std::println("[mpvx] GL surface lost: video track released");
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
        // Not the value from before the loss: reading it back raced with a quick lock/unlock (a
        // second loss read "no" and the video never came back), and the file may have changed.
        if (std::exchange(i.released, false)) {
            std::println("[mpvx] render context recreated: selecting video again (vid={})", i.restore_vid);
            const char* vid = i.restore_vid.c_str();
            (void)mpv_set_property_async(i.mpv, 0, "vid", MPV_FORMAT_STRING, static_cast<void*>(&vid));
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
