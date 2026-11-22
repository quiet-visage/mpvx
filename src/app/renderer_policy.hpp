#pragma once

// Renderer policy: Skia → FemtoVG → software (docs/glass-visual-language-ui-spec.md §3.2).
//
// Slint never falls back from Skia to FemtoVG on its own, and both FemtoVG (no GL) and
// slint::select_backend() (unmet requirements) abort the process instead of failing
// gracefully. So the order is kept across launches with a crash sentinel in state.toml:
// the renderer being tried is written before any Slint call and cleared once its first frame
// is confirmed. A launch that finds it still set demotes one step.

#include "app-window.h"
#include "mpvx/config.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace mpvx::app {

// Mirrors Theme.render-tier in ui/theme.slint.
enum class RenderTier : int { Unknown = 0, Gpu = 1, CpuSkia = 2, Software = 3 };

struct RendererDecision {
    bool select = false;  // call slint::select_backend (false: SLINT_BACKEND overrides)
    RendererChoice choice = RendererChoice::None;
    bool demoted = false; // the previous attempt crashed during renderer start-up
};

[[nodiscard]] int renderer_version_key() noexcept;
[[nodiscard]] RendererChoice demote(RendererChoice c) noexcept;
// `pending_alive`: the process that wrote the sentinel is still running (another instance).
[[nodiscard]] RendererDecision choose_renderer(const RendererState& s, bool env_override, int version_key,
                                               bool pending_alive = false) noexcept;
[[nodiscard]] std::string_view slint_renderer_name(RendererChoice c) noexcept;
// Notifier rejected = Slint software; RenderingSetup seen = GPU; neither = Skia CPU raster.
[[nodiscard]] RenderTier classify_tier(bool notifier_rejected, bool setup_seen) noexcept;
[[nodiscard]] std::string renderer_label(RendererChoice choice, RenderTier tier, slint::GraphicsAPI api,
                                         std::string_view env_backend);

class RendererBoot : public std::enable_shared_from_this<RendererBoot> {
public:
    // Before any Slint object exists: decide, write the sentinel, select the backend and arm the
    // re-exec guard. `state` is the loaded state.toml content.
    static std::shared_ptr<RendererBoot> start(const std::filesystem::path& state_path, const State& state,
                                               char** argv);

    // After MainWindow::create(): install the rendering notifier and the confirmation timer.
    // `on_confirmed` runs once on the GUI thread with the detected tier and a display label.
    void attach(MainWindow& ui, std::function<void(RenderTier, std::string label, bool demoted)> on_confirmed);

    // Clean shutdown: the event loop returned, so the renderer did not crash. Counts as
    // confirmation even if the user quit before the first-frame check ran.
    void finish_clean();

    // Settings → About "Retry GPU renderer": reset to Skia for the next launch.
    void reset_to_gpu();

    // The renderer state to persist (exit-time state write carries it through unchanged).
    [[nodiscard]] const RendererState& state() const noexcept { return state_; }
    [[nodiscard]] bool demoted() const noexcept;

    // Writes state.toml content on the library writer thread (set by main).
    std::function<void(const RendererState&)> persist;

private:
    void confirm();

    std::filesystem::path state_path_;
    RendererState state_;
    RendererDecision decision_;
    std::string env_backend_;
    bool notifier_rejected_ = false;
    bool setup_seen_ = false;
    bool confirmed_ = false;
    slint::GraphicsAPI api_ = slint::GraphicsAPI::Inaccessible;
    slint::Timer fallback_timer_;
    std::function<void(RenderTier, std::string, bool)> on_confirmed_;
};

} // namespace mpvx::app
