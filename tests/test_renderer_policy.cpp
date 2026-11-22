// Renderer policy: Skia → FemtoVG → software with a crash sentinel
// (docs/glass-visual-language-ui-spec.md §3.2, §17 "Renderer policy (unit)").

#include "app/renderer_policy.hpp"
#include "mpvx/config.hpp"

#include <catch2/catch_test_macros.hpp>
#include <string>

using mpvx::RendererChoice;
using mpvx::RendererState;
using mpvx::app::choose_renderer;
using mpvx::app::classify_tier;
using mpvx::app::RenderTier;

namespace {
RendererState at_key(int key, RendererChoice pending, RendererChoice confirmed) {
    RendererState s;
    s.pending = pending;
    s.confirmed = confirmed;
    s.version_key = key;
    return s;
}
} // namespace

TEST_CASE("Renderer policy picks Skia on a fresh install", "[renderer]") {
    const int key = mpvx::app::renderer_version_key();
    const auto d = choose_renderer(RendererState{}, false, key);  // version_key 0 != key
    CHECK(d.select);
    CHECK(d.choice == RendererChoice::Skia);
    CHECK_FALSE(d.demoted);
}

TEST_CASE("Renderer policy demotes one step after a crashed attempt", "[renderer]") {
    const int key = mpvx::app::renderer_version_key();
    CHECK(choose_renderer(at_key(key, RendererChoice::Skia, RendererChoice::Skia), false, key).choice
          == RendererChoice::Femtovg);
    CHECK(choose_renderer(at_key(key, RendererChoice::Femtovg, RendererChoice::Skia), false, key).choice
          == RendererChoice::Software);
    CHECK(choose_renderer(at_key(key, RendererChoice::Software, RendererChoice::Skia), false, key).choice
          == RendererChoice::Software);
    CHECK(choose_renderer(at_key(key, RendererChoice::Skia, RendererChoice::Skia), false, key).demoted);
}

TEST_CASE("A sentinel owned by a running instance does not demote", "[renderer]") {
    const int key = mpvx::app::renderer_version_key();
    const auto concurrent = choose_renderer(at_key(key, RendererChoice::Skia, RendererChoice::Skia), false, key, true);
    CHECK(concurrent.choice == RendererChoice::Skia);  // a second launch, not a crash
    CHECK_FALSE(concurrent.demoted);
    const auto crashed = choose_renderer(at_key(key, RendererChoice::Skia, RendererChoice::Skia), false, key, false);
    CHECK(crashed.choice == RendererChoice::Femtovg);
}

TEST_CASE("Renderer policy keeps the confirmed renderer", "[renderer]") {
    const int key = mpvx::app::renderer_version_key();
    const auto skia = choose_renderer(at_key(key, RendererChoice::None, RendererChoice::Skia), false, key);
    CHECK(skia.choice == RendererChoice::Skia);
    CHECK_FALSE(skia.demoted);
    const auto femto = choose_renderer(at_key(key, RendererChoice::None, RendererChoice::Femtovg), false, key);
    CHECK(femto.choice == RendererChoice::Femtovg);
    CHECK(femto.demoted);  // About offers "Retry GPU renderer"
}

TEST_CASE("Renderer policy resets to Skia when mpvx or Slint changes", "[renderer]") {
    const int key = mpvx::app::renderer_version_key();
    const auto d = choose_renderer(at_key(key - 1, RendererChoice::Femtovg, RendererChoice::Software), false, key);
    CHECK(d.choice == RendererChoice::Skia);
    CHECK_FALSE(d.demoted);
}

TEST_CASE("SLINT_BACKEND overrides the policy", "[renderer]") {
    const int key = mpvx::app::renderer_version_key();
    const auto d = choose_renderer(at_key(key, RendererChoice::Skia, RendererChoice::Skia), true, key);
    CHECK_FALSE(d.select);
    CHECK(d.choice == RendererChoice::None);
}

TEST_CASE("Render tier classification from the rendering notifier", "[renderer]") {
    CHECK(classify_tier(true, false) == RenderTier::Software);
    CHECK(classify_tier(false, true) == RenderTier::Gpu);
    CHECK(classify_tier(false, false) == RenderTier::CpuSkia);
}

TEST_CASE("Renderer state round-trips through state.toml", "[renderer][config]") {
    mpvx::State s;
    s.renderer.pending = RendererChoice::Femtovg;
    s.renderer.confirmed = RendererChoice::Software;
    s.renderer.version_key = mpvx::app::renderer_version_key();
    const std::string text = mpvx::serialize_state(s);
    CHECK(text.find("[renderer]") != std::string::npos);
    const auto back = mpvx::parse_state(text);
    CHECK(back.state.renderer == s.renderer);
}
