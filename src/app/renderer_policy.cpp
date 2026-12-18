#include "app/renderer_policy.hpp"

#include "fs_util.hpp"
#include "mpvx/core.hpp"

#include <chrono>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <format>
#include <print>
#include <unistd.h>

namespace mpvx::app {

namespace {

// Re-exec guard (§3.2 step 4): between select_backend() and the first confirmed frame, a crash
// on the GUI thread (FemtoVG's panic → abort, a driver SIGSEGV) re-executes mpvx, which then
// finds the sentinel and demotes. Rendering happens only on the GUI thread, so a crash on any
// other thread (mpv, the thumbnail worker's libmpv decode, the library scanner) is not a
// renderer crash: the handler puts back state.toml as it was loaded and lets the process die,
// so this attempt does not count against the renderer. Everything the handler touches is prepared
// before it is installed; execv, gettid, open, write, close and rename are async-signal-safe.
constexpr int kMaxReexec = 2;
constexpr int kGuardedSignals[] = {SIGABRT, SIGSEGV, SIGBUS};
char** g_argv = nullptr;
volatile std::sig_atomic_t g_guard_armed = 0;
pid_t g_gui_tid = 0;
struct sigaction g_previous[3];
// state.toml as loaded, restored on a non-GUI-thread crash. Built before arming and never
// modified while armed.
std::string g_restore_text;
std::string g_restore_path;
std::string g_restore_tmp;

void restore_state_unsentineled() noexcept {
    if (g_restore_path.empty()) return;
    const int fd = ::open(g_restore_tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    const char* p = g_restore_text.data();
    std::size_t left = g_restore_text.size();
    bool ok = true;
    while (left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        p += n;
        left -= static_cast<std::size_t>(n);
    }
    ::close(fd);
    if (ok) ::rename(g_restore_tmp.c_str(), g_restore_path.c_str());
}

extern "C" void reexec_handler(int sig) {
    if (g_guard_armed) {
        g_guard_armed = 0;
        if (::gettid() == g_gui_tid) {
            ::execv("/proc/self/exe", g_argv);
        } else {
            const int saved_errno = errno;
            restore_state_unsentineled();
            errno = saved_errno;
        }
    }
    // execv failed, not a renderer crash, or the guard is off: default action.
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

void arm_guard(char** argv, const std::filesystem::path& state_path, std::string restore_text) {
    int n = 0;
    if (const char* v = std::getenv("MPVX_RENDERER_REEXEC")) n = std::atoi(v);
    if (n >= kMaxReexec || argv == nullptr) return;
    // Still single-threaded here (no Slint, mpv or library threads yet), so setenv is safe.
    const std::string next = std::to_string(n + 1);
    ::setenv("MPVX_RENDERER_REEXEC", next.c_str(), 1);
    g_argv = argv;
    g_gui_tid = ::gettid();
    g_restore_text = std::move(restore_text);
    g_restore_path = state_path.string();
    g_restore_tmp = g_restore_path + ".crash-tmp";
    struct sigaction sa{};
    sa.sa_handler = reexec_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = static_cast<int>(SA_RESETHAND);
    for (int i = 0; i < 3; ++i) ::sigaction(kGuardedSignals[i], &sa, &g_previous[i]);
    g_guard_armed = 1;
}

void disarm_guard() {
    if (!g_guard_armed) return;
    g_guard_armed = 0;
    for (int i = 0; i < 3; ++i) ::sigaction(kGuardedSignals[i], &g_previous[i], nullptr);
}

std::string_view api_name(slint::GraphicsAPI api) {
    switch (api) {
    case slint::GraphicsAPI::OpenGL: return "OpenGL";
    case slint::GraphicsAPI::OpenGLES: return "OpenGL ES";
    case slint::GraphicsAPI::Vulkan: return "Vulkan";
    case slint::GraphicsAPI::Metal: return "Metal";
    case slint::GraphicsAPI::Direct3D: return "Direct3D";
    case slint::GraphicsAPI::Inaccessible: return "GPU";
    default: return "GPU";
    }
}

} // namespace

int renderer_version_key() noexcept {
    // 0.1.0 → 100; Slint 1.19.0 → 11900. key = app * 100000 + slint.
    constexpr auto parse = [](std::string_view v) {
        int parts[3] = {0, 0, 0};
        int i = 0;
        for (char c : v) {
            if (c == '.') { if (++i == 3) break; continue; }
            if (c >= '0' && c <= '9') parts[i] = parts[i] * 10 + (c - '0');
        }
        return parts[0] * 10000 + parts[1] * 100 + parts[2];
    };
    const int app = parse(APP_VERSION);
    const int slint = SLINT_VERSION_MAJOR * 10000 + SLINT_VERSION_MINOR * 100 + SLINT_VERSION_PATCH;
    return app * 100000 + slint;
}

RendererChoice demote(RendererChoice c) noexcept {
    switch (c) {
    case RendererChoice::Skia: return RendererChoice::Femtovg;
    case RendererChoice::Femtovg: return RendererChoice::Software;
    case RendererChoice::Software: return RendererChoice::Software;
    case RendererChoice::None: return RendererChoice::Skia;
    }
    return RendererChoice::Skia;
}

RendererDecision choose_renderer(const RendererState& s, bool env_override, int version_key,
                                 bool pending_alive) noexcept {
    if (env_override) return {.select = false, .choice = RendererChoice::None, .demoted = false};
    if (s.version_key != version_key) return {.select = true, .choice = RendererChoice::Skia, .demoted = false};
    // A sentinel owned by a running instance is not a crash: keep what is confirmed.
    if (s.pending != RendererChoice::None && !pending_alive) {
        return {.select = true, .choice = demote(s.pending), .demoted = true};
    }
    const RendererChoice c = s.confirmed == RendererChoice::None ? RendererChoice::Skia : s.confirmed;
    return {.select = true, .choice = c, .demoted = c != RendererChoice::Skia};
}

std::string_view slint_renderer_name(RendererChoice c) noexcept {
    switch (c) {
    case RendererChoice::Skia: return "skia";
    case RendererChoice::Femtovg: return "femtovg";
    case RendererChoice::Software: return "software";
    case RendererChoice::None: return "";
    }
    return "";
}

RenderTier classify_tier(bool notifier_rejected, bool setup_seen) noexcept {
    if (notifier_rejected) return RenderTier::Software;
    return setup_seen ? RenderTier::Gpu : RenderTier::CpuSkia;
}

std::string renderer_label(RendererChoice choice, RenderTier tier, slint::GraphicsAPI api,
                           std::string_view env_backend) {
    std::string name;
    switch (choice) {
    case RendererChoice::Skia: name = "Skia"; break;
    case RendererChoice::Femtovg: name = "FemtoVG"; break;
    case RendererChoice::Software: name = "Software"; break;
    case RendererChoice::None: name = std::format("SLINT_BACKEND={}", env_backend); break;
    }
    switch (tier) {
    case RenderTier::Gpu: name = std::format("{} · {}", name, api_name(api)); break;
    case RenderTier::CpuSkia: name = std::format("{} · CPU (no GPU surface)", name); break;
    case RenderTier::Software:
        name = choice == RendererChoice::Software ? std::string("Software (no glass effects)")
                                                  : std::format("{} · software", name);
        break;
    case RenderTier::Unknown: break;
    }
    return name;
}

std::shared_ptr<RendererBoot> RendererBoot::start(const std::filesystem::path& state_path, const State& state,
                                                  char** argv) {
    auto boot = std::shared_ptr<RendererBoot>(new RendererBoot());
    boot->state_path_ = state_path;
    boot->state_ = state.renderer;
    const char* env = std::getenv("SLINT_BACKEND");
    const bool env_override = env != nullptr && env[0] != '\0';
    if (env_override) boot->env_backend_ = env;
    const int key = renderer_version_key();
    // After a crash + re-exec the PID is unchanged, so our own PID in the sentinel is a crash.
    const int owner = state.renderer.pending_pid;
    const bool pending_alive = owner > 0 && owner != static_cast<int>(::getpid()) &&
        (::kill(owner, 0) == 0 || errno == EPERM);
    boot->decision_ = choose_renderer(state.renderer, env_override, key, pending_alive);
    if (!boot->decision_.select) return boot;

    if (boot->decision_.demoted && state.renderer.pending != RendererChoice::None) {
        std::println(stderr, "[mpvx] Renderer '{}' did not start last time; trying '{}'",
                     slint_renderer_name(state.renderer.pending), slint_renderer_name(boot->decision_.choice));
    }
    boot->state_.pending = boot->decision_.choice;
    boot->state_.pending_pid = static_cast<int>(::getpid());
    boot->state_.version_key = key;
    State with_sentinel = state;
    with_sentinel.renderer = boot->state_;
    (void)write_file_atomic(state_path, serialize_state(with_sentinel), /*durable=*/false);

    // A non-renderer crash puts back the state exactly as loaded: this attempt leaves no trace,
    // while a sentinel from an earlier real renderer crash still demotes next time.
    arm_guard(argv, state_path, serialize_state(state));
    slint::select_backend({.backend = "winit", .renderer = slint_renderer_name(boot->decision_.choice)});
#ifndef NDEBUG
    // Test hook (§17 renderer-policy integration test): simulate a crash in this renderer.
    if (const char* abort_in = std::getenv("MPVX_TEST_ABORT_IN");
        abort_in != nullptr && slint_renderer_name(boot->decision_.choice) == abort_in) {
        std::abort();
    }
#endif
    return boot;
}

void RendererBoot::attach(MainWindow& ui, std::function<void(RenderTier, std::string, bool)> on_confirmed) {
    on_confirmed_ = std::move(on_confirmed);
    std::weak_ptr<RendererBoot> weak = weak_from_this();
    const auto err = ui.window().set_rendering_notifier(
        [weak](slint::RenderingState s, slint::GraphicsAPI api) {
            auto self = weak.lock();
            if (!self || self->confirmed_) return;
            if (s == slint::RenderingState::RenderingSetup) {
                self->setup_seen_ = true;
                self->api_ = api;
            } else if (s == slint::RenderingState::AfterRendering) {
                // Not inside the render pass: properties change on the next event-loop turn.
                slint::Timer::single_shot(std::chrono::milliseconds(0), [weak]() {
                    if (auto s2 = weak.lock()) s2->confirm();
                });
            }
        });
    notifier_rejected_ = err.has_value() && *err == slint::SetRenderingNotifierError::Unsupported;
    // Slint software (notifier rejected) and Skia's CPU raster report no frames: confirm on time.
    fallback_timer_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(1500), [weak]() {
        if (auto self = weak.lock()) self->confirm();
    });
}

void RendererBoot::confirm() {
    if (confirmed_) return;
    confirmed_ = true;
    fallback_timer_.stop();
    disarm_guard();
    const RenderTier tier = classify_tier(notifier_rejected_, setup_seen_);
    if (decision_.select) {
        state_.pending = RendererChoice::None;
        state_.pending_pid = 0;
        state_.confirmed = decision_.choice;
        if (persist) persist(state_);
    }
    std::println("[mpvx] Renderer: {}", renderer_label(decision_.choice, tier, api_, env_backend_));
    if (on_confirmed_) on_confirmed_(tier, renderer_label(decision_.choice, tier, api_, env_backend_), demoted());
}

bool RendererBoot::demoted() const noexcept {
    return decision_.select && decision_.choice != RendererChoice::Skia;
}

void RendererBoot::finish_clean() {
    disarm_guard();
    if (!confirmed_ && decision_.select) {
        confirmed_ = true;
        state_.pending = RendererChoice::None;
        state_.pending_pid = 0;
        state_.confirmed = decision_.choice;
    }
}

void RendererBoot::reset_to_gpu() {
    state_.pending = RendererChoice::None;
    state_.pending_pid = 0;
    state_.confirmed = RendererChoice::Skia;
    state_.version_key = renderer_version_key();
    if (persist) persist(state_);
}

} // namespace mpvx::app
