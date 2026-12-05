# Glass Visual Language: UI/UX Specification

> **Document status:** `IMPLEMENTED` (2026-11-21). See §19 for the implementation notes and deviations.
> **Related specs:** [Video Picker](video-picker-ui-spec.md) · [Mini Player](mini-player-ui-spec.md) · [Main Media Controls](main-media-controls-ui-spec.md) · [Configuration UI](configuration-ui-spec.md)
> **Toolchain:** Slint `1.19.0` ([`cmake/Dependencies.cmake:44`](../cmake/Dependencies.cmake#L44)), C++26 reflection config ([`include/mpvx/config.hpp`](../include/mpvx/config.hpp))

This spec moves the mpvx library, header, and mini player to a **luminance-layered glass** visual language with two polarities (obsidian dark and alabaster light). For each design principle it lists the gap in the current code, with file and line references, then gives normative changes, tokens, data-model additions, performance rules, and tests.

Keywords **MUST**, **SHOULD**, and **MAY** are normative.

---

## 0. Principle → Section Map

| # | Design principle | Current gap (summary) | Spec section |
|---|---|---|---|
| P1 | Adaptive dual-polarity surfaces | Dark only. Every token is a constant. 43 hex literals are hard-coded outside the theme. | §3, §4 |
| P2 | Specular hairline definition | Borders are flat 1px outer strokes. No inner highlight anywhere. | §5 |
| P3 | Dynamic ambient color bleed | Picker background is a flat `#090a0f`. No color data is extracted from thumbnails. | §6 |
| P4 | Detached floating chrome | Header is an edge-to-edge gradient strip. Sidebar uses hard 1px dividers. | §7 |
| P5 | Tactile micro-interactions, no loud accent | Selected sidebar rows use an indigo tint, an indigo bar, and indigo icons. Durations are scattered literals. | §8 |
| P6 | Edge-diffused hero stage | Does not exist. Home opens directly on the Continue Watching shelf. | §9 |
| P7 | Concentric framed media cards and clean titles | Cards are a bare thumbnail with loose text. Titles keep release tags (`"Blade Runner 2049 2160p"`). Resolution is probed but never shown. | §10 |
| P8 | Focus-driven elevation | No keyboard navigation in the grid. Hover only scales the image. | §10.6, §11 |
| P9 | Floating HUD mini player | Mostly there. Missing the specular edge and a shared surface primitive, and it still uses an indigo drag accent. | §12 |

---

## 1. Scope

**In scope:** library picker (sidebar, grid, shelves, new hero), header in Picker and Settings layouts, popovers, context menu, toast, mini player tile and pill, settings surfaces (tokens only), and the C++ data needed to support them (title parsing, technical metadata, ambient color, hero still).

**Out of scope:** the full-screen player HUD (top bar in Player mode and the controls bar). It stays an immersive gradient over video, see [`controls.slint:55`](../ui/components/controls.slint#L55) and [`top-bar.slint:58-59`](../ui/components/top-bar.slint#L58-L59). It only picks up the new media-chrome tokens (§4.3), and those keep their current values.

---

## 2. Current State Audit (Evidence)

### 2.1 Surfaces and color

| Finding | Evidence |
|---|---|
| The theme is single-polarity: every token is a literal `out property` with no mode input. | [`ui/theme.slint:192-308`](../ui/theme.slint#L192-L308) |
| The window canvas is pure black and the picker paints its own near-black slab over it. | `canvas-bg: #000000` [`theme.slint:194`](../ui/theme.slint#L194); `picker-bg: #090a0f` [`theme.slint:234`](../ui/theme.slint#L234), applied at [`video-picker.slint:48`](../ui/components/picker/video-picker.slint#L48) |
| Settings uses the same flat slab. | [`settings-view.slint:106`](../ui/components/settings/settings-view.slint#L106) |
| Hard-coded colors bypass the theme: **43** hex literals in 15 files outside `theme.slint`. The largest offenders are `mini-corner-guides.slint` (9), `video-card.slint` (6), and `settings/buttons.slint` (6). | e.g. vignette `#00000040` [`video-card.slint:68`](../ui/components/picker/video-card.slint#L68); search fill `#ffffff10` [`top-bar.slint:252`](../ui/components/top-bar.slint#L252); guide indigo [`mini-corner-guides.slint:7-9`](../ui/components/mini-corner-guides.slint#L7-L9) |
| No surface hierarchy. Popovers, sidebar, toast, context menu, and pill all share `popover-bg #12141ae6` with a `#ffffff1f` stroke. | [`theme.slint:199-200`](../ui/theme.slint#L199-L200), [`theme.slint:235-236`](../ui/theme.slint#L235-L236); used at [`popovers.slint:120-122`](../ui/components/popovers.slint#L120-L122), [`app-window.slint:946`](../ui/app-window.slint#L946), [`video-picker.slint:272`](../ui/components/picker/video-picker.slint#L272), [`mini-pill.slint:18-20`](../ui/components/mini-pill.slint#L18-L20) |
| No appearance setting exists in config. | `InterfaceConfig` has only `hud_hide_delay_ms` and `remember_sidebar` [`config.hpp:82-90`](../include/mpvx/config.hpp#L82-L90) |

### 2.2 Edges

| Finding | Evidence |
|---|---|
| Every container edge is a single outer stroke that brightens on hover. None has an inner highlight. | Card [`video-card.slint:38-40`](../ui/components/picker/video-card.slint#L38-L40); sidebar [`sidebar.slint:71-72`](../ui/components/picker/sidebar.slint#L71-L72); mini ring [`mini-overlay.slint:176-185`](../ui/components/mini-overlay.slint#L176-L185); window ring [`app-window.slint:996-1003`](../ui/app-window.slint#L996-L1003) |

### 2.3 Header and navigation

| Finding | Evidence |
|---|---|
| The top bar is a full-width 64px strip with a black gradient in **every** mode, including Picker, where nothing sits beneath it but the canvas. | [`top-bar.slint:58-59`](../ui/components/top-bar.slint#L58-L59), gradient [`theme.slint:196`](../ui/theme.slint#L196) |
| In Picker mode the search box and sort pill are right-aligned, not centered, and a `"mpvx"` wordmark takes the left of the center area. | [`top-bar.slint:210-218`](../ui/components/top-bar.slint#L210-L218), [`top-bar.slint:240-248`](../ui/components/top-bar.slint#L240-L248). The settings search is already centered, which shows the pattern works: [`top-bar.slint:345-350`](../ui/components/top-bar.slint#L345-L350) |
| The sidebar is split by hard 1px divider lines. | [`sidebar.slint:104-108`](../ui/components/picker/sidebar.slint#L104-L108), [`sidebar.slint:200-204`](../ui/components/picker/sidebar.slint#L200-L204) |
| Picker content starts below the header and is clipped, so nothing ever passes beneath the chrome and translucency has nothing to show. | `padding-top: Theme.top-bar-content-height + 4px` [`video-picker.slint:52`](../ui/components/picker/video-picker.slint#L52); `clip: true` [`video-picker.slint:72-73`](../ui/components/picker/video-picker.slint#L72-L73) |

### 2.4 Accent usage on active states

| Finding | Evidence |
|---|---|
| A selected nav row stacks three accent signals: indigo tint, a 3px indigo bar, and indigo icon colorize. | `popover-item-active: #818cf826` [`theme.slint:202`](../ui/theme.slint#L202); [`sidebar.slint:13`](../ui/components/picker/sidebar.slint#L13), [`:18-25`](../ui/components/picker/sidebar.slint#L18-L25), [`:38`](../ui/components/picker/sidebar.slint#L38); folder rows repeat it at [`:128`](../ui/components/picker/sidebar.slint#L128), [`:133-140`](../ui/components/picker/sidebar.slint#L133-L140), [`:176`](../ui/components/picker/sidebar.slint#L176) |
| Progress is indigo on cards and in the mini player, but **white** in the main seek bar. | `progress-fill: #818cf8` [`theme.slint:245`](../ui/theme.slint#L245) used at [`video-card.slint:177`](../ui/components/picker/video-card.slint#L177), [`mini-overlay.slint:171`](../ui/components/mini-overlay.slint#L171); `seek-fill: #ffffff` [`theme.slint:219`](../ui/theme.slint#L219) |
| The watched checkmark is indigo. | [`video-card.slint:110`](../ui/components/picker/video-card.slint#L110) |
| Mini drag state and corner guides use indigo. | [`mini-overlay.slint:179-180`](../ui/components/mini-overlay.slint#L179-L180); [`mini-corner-guides.slint:7-9, 22-24, 36`](../ui/components/mini-corner-guides.slint#L7-L36) |

### 2.5 Cards, titles, metadata

| Finding | Evidence |
|---|---|
| The card is a thumbnail frame with text floating loose below it. No container holds both. | [`video-card.slint:34-42`](../ui/components/picker/video-card.slint#L34-L42) (frame), [`:198-218`](../ui/components/picker/video-card.slint#L198-L218) (metadata on bare canvas) |
| Title cleanup only swaps separators for spaces. Release tags survive into the UI. | [`library.cpp:1660-1712`](../src/library.cpp#L1660-L1712); the test asserts `"Blade.Runner.2049.2160p.mkv"` → `"Blade Runner 2049 2160p"` at [`test_library.cpp:84-85`](../tests/test_library.cpp#L84-L85) |
| The subtitle is a prose string (`"MKV · 1.2 GB"`, `"12:34 left"`), not structured badges. | [`library.cpp:1728-1741`](../src/library.cpp#L1728-L1741) |
| Resolution is probed and **persisted** but never reaches the UI. | Stored in `MediaIndexRecord.width/height` at [`library.cpp:3313-3317`](../src/library.cpp#L3313-L3317), struct [`library.hpp:159-167`](../include/mpvx/library.hpp#L159-L167). Missing from `ScannedVideoItem` [`library.hpp:91-104`](../include/mpvx/library.hpp#L91-L104), `ThumbnailUpdate` [`library.hpp:140-149`](../include/mpvx/library.hpp#L140-L149), and `VideoEntry` [`theme.slint:72-84`](../ui/theme.slint#L72-L84) |
| Codec is not captured anywhere. | `VideoTrackProbeResult` / `ContainerProbeResult` have dimensions and cover data only: [`library.hpp:261-277`](../include/mpvx/library.hpp#L261-L277) |
| Card height uses four independent magic offsets that must agree. | `+54px` [`video-card.slint:15`](../ui/components/picker/video-card.slint#L15); `+70px` [`video-picker.slint:154, 161, 217`](../ui/components/picker/video-picker.slint#L154); `+106px` and `+58px` [`shelf-row.slint:14, 89`](../ui/components/picker/shelf-row.slint#L14) |
| Thumbnails are 320×180. Too small for a widescreen hero. | [`library.hpp:31-32`](../include/mpvx/library.hpp#L31-L32) |

### 2.6 Focus and elevation

| Finding | Evidence |
|---|---|
| The picker has no `FocusScope` and no focus state. Cards respond to the pointer only. | `grep focus ui/components/picker/` returns nothing. Hover is computed only from `card-touch`/`menu-touch` at [`video-card.slint:12`](../ui/components/picker/video-card.slint#L12) |
| The Picker keymap has no directional or activate actions. Arrow keys are bound only in the Player context, so they are free in Picker. | Library actions [`keymap.hpp:334-341`](../include/mpvx/keymap.hpp#L334-L341); arrows [`keymap.hpp:315-319`](../include/mpvx/keymap.hpp#L315-L319) (all `Ctx::Player`) |
| Hover "elevation" is a 3.5% image zoom plus a dark vignette and a 44px play disc. There is no lift. | [`video-card.slint:56-63`](../ui/components/picker/video-card.slint#L56-L63), [`:66-90`](../ui/components/picker/video-card.slint#L66-L90) |

### 2.7 Constraints already in force

These rules come from earlier specs and code comments. The new design MUST respect them:

- **Mini player motion rules** ([`mini-player-ui-spec.md` §4.5](mini-player-ui-spec.md)): no opacity on the picker during a morph; no blurred shadow while geometry animates; no layout children inside the moving rect.
- **No per-item blurred shadows in long lists**: [`keycap.slint:6-7`](../ui/components/settings/keycap.slint#L6-L7) avoids `drop-shadow` on ~60 keycaps because each one is re-blurred on every repaint.
- **Picker crossfade** only for the no-video case: [`app-window.slint:128-129, 541-547`](../ui/app-window.slint#L128).

---

## 3. Platform Capabilities (Verified)

Each feature below was checked by compiling a probe with the project's own compiler, `build/dev-debug/_deps/slintprebuilt-src/bin/slint-compiler` (1.19.0):

| Feature | Result | Use in this spec |
|---|---|---|
| `backdrop-blur: <length>` on `Rectangle` | ✅ compiles (`BackdropBlur` item in `slint_internal.h:1649`). **Renders on Skia and FemtoVG, ignored by the software renderer** (§3.1) | Frosted chrome (§5) |
| `inner-shadow-color/-blur/-offset-y` | ✅ compiles. **Renders on Skia and FemtoVG, ignored by software. Paints over the border** (§3.1) | Specular inner hairline (§5) |
| `@radial-gradient(circle, …)`, `@conic-gradient` | ✅ compiles | Ambient wash (§6) |
| Per-corner `border-*-radius` | ✅ compiles | Concentric cards (§10) |
| `transform-scale` on `Rectangle` | ✅ compiles | Press feedback (§8) |
| `Palette.color-scheme` / `ColorScheme.dark` | ✅ compiles | System appearance (§4.1) |
| `backdrop-filter`, `blur`, `font-features` (`tnum`) | ❌ unknown property | No tabular figures. Use fixed-width badges (§10.4) |

### 3.1 Runtime render probe (2026-11-21)

The prebuilt enables `RENDERER_FEMTOVG`, `RENDERER_SKIA`, and `RENDERER_SOFTWARE` (`include/slint/private/slint_generated_public.h:36-40`). The repo does not pick a backend. A probe scene was rendered through the Slint interpreter with `Window::take_snapshot()` at `SLINT_SCALE_FACTOR=1`, once per `SLINT_BACKEND`, and the pixels were read back. Each rect is 80×40 at y = 10, with a `#202020` fill, a 1px red border, and a green inner shadow (`offset-y: 1px`, `blur: 0`):

| Probe | `winit-skia` (default here: snapshot is byte-identical to the unset-backend run) | `winit-femtovg` | `winit-software` |
|---|---|---|---|
| Border + inner shadow, top rows y = 10, 11, 12 | **green**, fill, fill: the border's top row is overwritten | **green**, fill, fill | red, fill, fill (no shadow drawn) |
| Same rect, left / right / bottom edge | red border intact | red border intact | red border intact |
| Inner shadow `offset-y: 2px` + border | green, green: border gone, 1px leaks into the fill | same | red only |
| Radius 14 rect, top center | green over the border | same | red only |
| **Fix:** border on outer rect, highlight on a child inset 1px (radius 13) | y = 10 red, y = 11 green ✅ | ✅ | n/a |
| `backdrop-blur: 8px` over 2px white/black stripes | min 86 / max 128 (blurred) | min 85 / max 127 | min 0 / max 255 (**not blurred**) |

Findings:
1. The inner shadow is drawn **inside the element's outer bounds, on top of its border**. It does not sit inside the border box the way CSS `inset` does. A same-element `offset-y: 1px` highlight therefore *replaces* the top segment of the 1px outer hairline. The ring loses its top edge while sides and bottom keep it. §5.1 MUST use the inset-child construction.
2. The Slint software renderer draws neither effect, so effect availability cannot be a compile-time constant (§3.2).
3. The GPU renderers agree pixel for pixel on edge placement, so one construction works on both.
4. **Rounded clipping needs the radius bound next to `clip: true`.** When a component declares `clip: true` but its `border-radius` is set on the instance from outside, Slint 1.19 clips to a square on Skia: probe corner pixel (11,11) is the child color, not the background. Binding `border-radius` inside the component (from an input property) clips correctly. This was the cause of the square-cornered mini tile; `VideoView` now takes `corner-radius`.

Remaining Phase 0 work is **cost**, not support: measure frame time with blur on representative surfaces (§15).

### 3.2 Renderer policy (decided 2026-11-21): Skia → FemtoVG → software

**Selection and fallback behavior, measured** with the same probe. "No GPU" means EGL, GLX, and Vulkan loaders were pointed at nothing (`__EGL_VENDOR_LIBRARY_FILENAMES=/dev/null __GLX_VENDOR_LIBRARY_NAME=none VK_ICD_FILENAMES=/dev/null VK_DRIVER_FILES=/dev/null`). The renderer was identified by byte-comparing snapshots against the per-renderer references in §3.1:

| Run | Result | Notifier (`set_rendering_notifier`) |
|---|---|---|
| GPU, nothing selected | Skia on OpenGL | accepted, `RenderingSetup` with `GraphicsAPI::OpenGL` |
| GPU, `select_backend({.renderer = "skia"})` | Skia on OpenGL | same |
| GPU, `select_backend({.renderer = "femtovg"})` | FemtoVG on OpenGL | same |
| GPU, `select_backend({.renderer = "software"})` | Slint software | **rejected** |
| No GPU, unset / `SLINT_BACKEND=winit-skia` / select `skia` | Skia logs *"Failed to initialize Skia opengl surface … Falling back"*, then *"…wgpu surface … Falling back to the next surface candidate"*, and lands on **Skia CPU raster** (identical to explicit `skia-software`). **Inner shadow and blur both still render** (stripe row min 86 / max 128) | accepted, but `RenderingSetup` **never fires** |
| No GPU, select `femtovg` | **process aborts**: Rust panic *"Error creating OpenGL display … with glutin"*, exit 134, core dump | — |
| No GPU, select `software` | Slint software | rejected |

Consequences:
1. **Slint never falls back from Skia to FemtoVG.** Skia has its own internal chain (OpenGL → wgpu → CPU raster), and its CPU raster keeps the full glass look.
2. **Neither FemtoVG nor `select_backend` can fail gracefully.** Both abort the process ([`slint.h:888-890`](../build/dev-debug/_deps/slintprebuilt-src/include/slint/slint.h): *"Aborts the program … if the requirements can't be met"*). An ordered fallback across renderers therefore needs a **crash sentinel** kept by mpvx. A `try`/`catch` cannot do it.
3. The notifier identifies the renderer class with no pixel readback, which replaces the snapshot self-test that E16 originally proposed.

**Policy (normative):**

| Order | Renderer | Selected with | Entered when |
|---|---|---|---|
| 1 | **Skia**, including its internal OpenGL → wgpu → CPU-raster chain | `slint::select_backend({.backend = "winit", .renderer = "skia"})` | default |
| 2 | **FemtoVG** (OpenGL) | `…{.renderer = "femtovg"}` | Skia **crashed** during renderer start-up on the previous attempt |
| 3 | **Slint software** | `…{.renderer = "software"}` | FemtoVG crashed too |

- **Skia CPU raster is not demoted to FemtoVG.** Skia only lands on CPU after its OpenGL display creation fails, and that is exactly the failure that makes FemtoVG abort (table above). Trying FemtoVG there would add a guaranteed crash and gain nothing. FemtoVG is for the case where Skia *crashes* (for example a driver bug in Skia's GL path) while plain GL still works.
- **User override wins.** If `SLINT_BACKEND` is set, mpvx calls no `select_backend` and keeps no sentinel. It still detects the tier (below).
- **Crash sentinel.** `State` gains `[=cfg::state{}] RendererState renderer { std::string pending; RendererChoice confirmed; std::string version_key; }`, which is never shown in Settings.
  1. At start-up, before any Slint call ([`main.cpp:520`](../src/main.cpp#L520)), read `state.toml`. If `pending` is non-empty, the previous launch died between choosing that renderer and confirming its first frame, so demote one step from `pending`. Otherwise use `confirmed`. When `version_key` (mpvx version + Slint version) changes, reset to Skia, because a driver or library update may have fixed the crash.
  2. Write `pending = <choice>` **synchronously** with `write_file_atomic` ([`fs_util.cpp:42-60`](../src/fs_util.cpp#L42-L60)), then call `select_backend`. No `fsync` is needed: the sentinel only has to survive a *process* crash, and the page cache does. That keeps start-up within the picker's boot budget ([Video Picker spec §1.1](video-picker-ui-spec.md)).
  3. **Confirm** on the first `RenderingState::AfterRendering`. For Slint software (notifier rejected) and Skia CPU (no notifier callbacks), confirm on a one-shot 1.5 s timer after `show()`. Confirming clears `pending` and sets `confirmed` through the library writer thread (`library->write_file`, as at [`main.cpp:1261`](../src/main.cpp#L1261)), so the GUI thread does no IO. The exit-time state write ([`main.cpp:1261`](../src/main.cpp#L1261)) MUST carry `renderer` through unchanged.
  4. **SHOULD: re-exec instead of asking the user to relaunch.** Between `select_backend` and confirmation only, install `SIGABRT`/`SIGSEGV`/`SIGBUS` handlers. They `execv("/proc/self/exe", argv)` with argv and env prepared beforehand (`execv` is async-signal-safe). The sentinel is already on disk, so the new process demotes by itself. `MPVX_RENDERER_REEXEC=<n>` caps this at 2 re-execs. Default handlers are restored at confirmation, so later, unrelated crashes behave normally. Worst case the user sees the window flicker once or twice; they never see a dead app.
- **Diagnostics.** Settings → About shows `Renderer: Skia (OpenGL)` / `Skia (CPU)` / `FemtoVG (OpenGL)` / `Software`, plus why it was demoted. When `confirmed` isn't Skia, a **Retry GPU renderer** button resets the sentinel and asks for a restart.

**Render tiers** (detected at runtime, drive `Theme.render-tier`, §4.1):

| Tier | Detected by | Backdrop blur | Specular edge | Ambient wash |
|---|---|---|---|---|
| `gpu` (Skia or FemtoVG) | notifier accepted **and** `RenderingSetup` received | ✅ | ✅ | animated |
| `cpu-skia` | notifier accepted, no `RenderingSetup` by first-frame confirmation | **off by default**: 24px CPU blur on the rail, sidebar, and popovers while scrolling is the cost Phase 0 must measure before enabling | ✅ (cheap) | color changes **cut**, no 600 ms animation (each frame would re-raster a full-window gradient on CPU) |
| `software` | notifier rejected | ✕ (not rendered) | ✕ (not rendered) | static, cut |
| `unknown` | before detection | ✕ (solid fallback) | ✅ | static |

---

## 4. Token System: Dual Polarity

### 4.1 Mode resolution

Add to `InterfaceConfig` ([`config.hpp:82`](../include/mpvx/config.hpp#L82)). Settings → General shows these automatically through reflection:

```cpp
enum class Appearance : uint8_t {
    System [[=cfg::name("system"), =cfg::label("Match system")]],
    Dark   [[=cfg::name("dark"),   =cfg::label("Dark")]],
    Light  [[=cfg::name("light"),  =cfg::label("Light")]],
};

[[=cfg::label("Appearance")]]                  Appearance appearance = Appearance::System;
[[=cfg::label("Ambient glow"), =cfg::help("Tint the library background with colors from the video you're looking at.")]]
bool ambient_glow = true;
[[=cfg::label("Reduce transparency"), =cfg::help("Use solid panels instead of frosted glass.")]]
bool reduce_transparency = false;
```

`Theme` gains inputs, and every color token becomes a function of `dark`:

```slint
export global Theme {
    in property <int>  appearance: 0;            // 0 system, 1 dark, 2 light (mirrors mpvx::Appearance)
    in property <int>  render-tier: 0;           // 0 unknown, 1 gpu, 2 cpu-skia, 3 software (§3.2)
    in property <bool> cpu-blur-allowed: false;  // Phase 0 decides; enables blur on cpu-skia
    in property <bool> reduce-transparency: false;
    out property <bool> dark: appearance == 1 || (appearance == 0 && Palette.color-scheme != ColorScheme.light);
    out property <bool> glass: !reduce-transparency
        && (render-tier == 1 || (render-tier == 2 && cpu-blur-allowed));
    out property <bool> animate-ambient: render-tier == 1;
    out property <color> canvas-bg: dark ? #07080b : #f5f2ec;
    // …
}
```

- **MUST:** changing the mode applies live, with no restart. Every token is a binding, so this comes for free.
- **MUST:** when `appearance == System` and the OS gives no color scheme, fall back to dark. This matches the current look.
- **MUST:** all 43 hard-coded hex literals (§2.1) move into named tokens. A CI grep SHOULD fail on `#[0-9a-f]{6,8}` in `ui/**/*.slint` outside `theme.slint`.

### 4.2 Surface tokens (theme-following)

| Token | Dark (obsidian / smoked glass) | Light (alabaster / porcelain) | Replaces | Use |
|---|---|---|---|---|
| `canvas-bg` | `#07080b` | `#f5f2ec` | `canvas-bg`, `picker-bg` | Window base under everything |
| `glass-chrome` | `#14161cb3` | `#fbfaf7b3` | `popover-bg`, `sidebar-bg` | Rail, sidebar, popovers, toast, pill (with blur) |
| `glass-chrome-solid` | `#14161cf5` | `#fbfaf7f7` | (new) | Same surfaces when `!Theme.glass` |
| `glass-card` | `#ffffff08` | `#ffffff99` | `card-bg` | Card backing at rest (no blur, §5.2) |
| `glass-card-raised` | `#ffffff12` | `#ffffffd9` | (new) | Hovered or focused card |
| `glass-raised` | `#ffffff14` | `#ffffffe6` | `popover-item-active`, `btn-circle-active` | Selected nav row, active pill, pressed toggle |
| `glass-hover` | `#ffffff0d` | `#1c19170a` | `popover-item-hover`, `settings-row-hover` | Hover wash on rows and pills |
| `hairline` | `#ffffff14` | `#1c191714` | `card-border`, `sidebar-border`, `popover-border` | Outer 1px edge |
| `hairline-strong` | `#ffffff33` | `#1c191729` | `card-border-hover` | Hover, focus, or selected outer edge |
| `specular` | `#ffffff1f` | `#ffffffe6` | (new) | Inner 1px top highlight (§5.1) |
| `specular-strong` | `#ffffff38` | `#ffffff` | (new) | Inner highlight on raised or focused surfaces |
| `text-primary` | `#f5f5f4` | `#1c1917` | `text-primary` | |
| `text-secondary` | `#d6d3d1` | `#44403c` | `text-secondary` | |
| `text-muted` | `#a8a29e` | `#6b645e` | `text-muted` | Must reach ≥ 4.5:1 on `canvas-bg` and `glass-chrome-solid` |
| `icon-primary/-muted/-disabled` | `text-primary` / `#ffffff99` / `#ffffff40` | `text-primary` / `#1c191799` / `#1c191740` | same | Icons are colorized, so the SVG convention (`stroke="#000"`) works in both modes |
| `accent` | `#818cf8` | `#4f46e5` | `icon-accent`, `focus-ring`, `toggle-track-on` | **Only** for focus rings, toggles, text links (§8.3) |
| `ambient-strength` | `0.22` | `0.12` | (new) | Alpha multiplier for the wash (§6) |
| `lift-shadow` | `#00000073` | `#1c191726` | (new) | The single lifted-card shadow (§10.6) |

### 4.3 Media-chrome tokens (always dark)

Chrome drawn **over video or thumbnails** keeps dark polarity in both modes, because the artwork underneath is unpredictable. This group never flips:

| Token | Value | Replaces / used by |
|---|---|---|
| `media-scrim` | `#00000066` | `mini-scrim` [`theme.slint:269`](../ui/theme.slint#L269) |
| `media-chip` | `#0a0b0eb3` | `pill-bg` [`theme.slint:246`](../ui/theme.slint#L246): watched pill, card `⋯`, mini chips |
| `media-hairline` | `#ffffff24` | hard-coded `#ffffff24` at [`video-card.slint`](../ui/components/picker/video-card.slint) |
| `media-track` / `media-fill` | `#ffffff38` / `#ffffff` | `progress-track/-fill`: card and mini progress become **white**, matching `seek-fill` |
| `hud-gradient-top/-bottom` | unchanged | Player HUD (out of scope) |

### 4.4 Geometry and motion tokens

| Token | Value | Notes |
|---|---|---|
| `chrome-inset` | `8px` | Gap between window edge and floating rail or sidebar |
| `rail-height` | `44px` | |
| `rail-radius` | `22px` | Capsule. Concentric with 32px inner controls at 6px padding (22 − 6 = 16 = 32/2) |
| `rail-bottom` | `chrome-inset + rail-height` = `52px` | **Replaces** `top-bar-content-height` for Picker/Settings layout math |
| `card-pad` | `6px` | |
| `card-radius-outer` | `14px` | |
| `card-radius-inner` | `card-radius-outer − card-pad` = `8px` | Concentric rule (§10.1) |
| `card-gap` | `20px` | Was 16px |
| `card-meta-height` | `64px` | Title + episode line + badge row (8 + 17 + 2 + 14 + 5 + 18) |
| `motion-fast` | `120ms ease-out` | Hover color or fill |
| `motion-base` | `160ms ease-out` | Lift, hairline, specular |
| `motion-press` | `80ms ease-out` | `transform-scale` press |
| `motion-view` | `220ms ease-out` | View crossfade (existing) |
| `motion-ambient` | `600ms ease-in-out` | Ambient color shift |

`mini-top-margin` and `mini-top-drag-edge-pad` ([`theme.slint:259, 262`](../ui/theme.slint#L259)) are currently hand-computed in comments from the old 56/64px header. They MUST become bindings: `rail-bottom + mini-margin` (68px) and `rail-bottom + 4px` (56px). Tests in [`tests/test_mini_player_ui.cpp`](../tests/test_mini_player_ui.cpp) that assert top-corner positions MUST read the token, not a literal.

---

## 5. Glass Surface Primitive (P1, P2)

### 5.1 `GlassSurface` component

New file `ui/components/glass-surface.slint`. It is the only place that knows how to draw glass:

```slint
export enum GlassLevel { Card, Chrome, Raised }

export component GlassSurface inherits Rectangle {
    in property <GlassLevel> level: GlassLevel.Chrome;
    in property <bool> raised: false;        // hover / focus / selected
    in property <bool> media: false;         // over video: use media-* tokens
    in property <length> radius: Theme.card-radius-outer;

    border-radius: root.radius;
    background: /* level × raised × Theme.glass → token from §4.2 / §4.3 */;
    backdrop-blur: (Theme.glass && root.level != GlassLevel.Card) ? 24px : 0px;
    border-width: 1px;
    border-color: root.raised ? Theme.hairline-strong : Theme.hairline;
    animate background, border-color { duration: Theme.motion-base; easing: ease-out; }

    // Specular edge. It MUST live on a child inset by the border width: Slint paints
    // inner-shadow over the element's own border (§3.1), so putting it on the parent
    // would erase the top segment of the hairline.
    specular := Rectangle {
        x: 1px; y: 1px;
        width: parent.width - 2px; height: parent.height - 2px;
        border-radius: max(0px, root.radius - 1px);   // concentric with the outer edge
        inner-shadow-color: root.raised ? Theme.specular-strong : Theme.specular;
        inner-shadow-offset-y: 1px;
        inner-shadow-blur: 0px;
        animate inner-shadow-color { duration: Theme.motion-base; easing: ease-out; }
    }
    @children
}
```

- **Edge stack (normative), outside in:** row 0 is the outer `hairline` (border), row 1 is the `specular` (inset child), then the fill. Both are 1px and neither covers the other. Verified on Skia and FemtoVG (§3.1).
- **MUST NOT** put `inner-shadow-*` on any element that also has `border-width > 0`. A lint check SHOULD enforce this (one regex per element block in `ui/**/*.slint`).
- Content goes in `@children`, declared after `specular`, so the highlight sits beneath content. Children that fill the whole surface edge to edge, like the card thumbnail, are inset by `card-pad` and never cover it.
- The software renderer draws no inner shadow (§3.1), so the edge falls back to a plain hairline there. That's acceptable because the hairline alone still defines the edge.
- **Specular hairline (P2):** every floating container (rail, sidebar, popovers, toast, context menu, cards, mini tile ring, pill) MUST be a `GlassSurface` or wrap one. Dark mode reads as etched smoked glass (faint white top edge over a faint white outline). Light mode reads as frosted acrylic (bright white top edge over a faint warm-dark outline).
- The outer ring of the window ([`app-window.slint:996-1003`](../ui/app-window.slint#L996-L1003)) uses `hairline` and also gets `specular`.

### 5.2 Blur budget (normative)

1. `backdrop-blur` is allowed **only** on single-instance chrome: rail, sidebar, popovers, context menu, toast, mini pill, hero resume pill, and mini tile chips. Never on cards. Up to 8 columns × N rows would be re-blurred on every scroll frame, the same cost [`keycap.slint:6-7`](../ui/components/settings/keycap.slint#L6-L7) already avoids. Cards sit over the ambient wash, which is a smooth gradient, so blurring it would look the same anyway.
2. Blur radius is fixed at `24px`. A blurred surface MUST NOT animate its own size. Translation is fine. This mirrors mini spec §4.5 rule 3.
3. Blur over **live video** (mini chips) is allowed only if the Phase 0 measurement keeps tile render under 2 ms at 60 fps. Otherwise those chips use `media-chip` without blur.

### 5.3 Fallback

When `!Theme.glass` (tier `unknown`, `software`, or `cpu-skia` without `cpu-blur-allowed`, or Reduce transparency is on, §3.2), every `Chrome` surface uses `glass-chrome-solid`. Hairline and specular stay, so the look remains defined and only the frosting goes. Text-contrast requirements (§13) are checked against the **solid** fills, so they hold in both cases.

---

## 6. Ambient Color Bleed (P3)

### 6.1 Color extraction (C++)

- **Where:** in the thumbnail worker, right after a thumbnail's pixels exist. That covers fresh generation near [`library.cpp:3305-3317`](../src/library.cpp#L3305-L3317) and cache load via `read_mpxt_thumbnail`. It is off the GUI thread, which keeps the zero-UI-lock guarantee from the [Video Picker spec §1.5](video-picker-ui-spec.md).
- **Algorithm:** sample the 320×180 RGBA buffer on a 32×18 grid (576 samples). Convert to OKLCH. Weight each sample by `chroma × (1 − |L − 0.6|)` so saturated mid-tones win and black bars or blown highlights do not. Average in OKLab, then clamp: L ∈ [0.45, 0.70], C ≤ 0.14. If total weight is under a threshold (a grayscale frame), return "neutral" (alpha 0).
- **Persistence:** pack the color into the existing `MediaIndexRecord::reserved` ([`library.hpp:165`](../include/mpvx/library.hpp#L165)). Nothing reads or writes `reserved` today (no occurrences in `library.cpp`). The record stays 32 bytes (`static_assert` at `:167`), so the index format version does not change. Encoding: `R | G<<8 | B<<16 | state<<24`, stored little-endian because records are copied raw ([`library.cpp:2048-2081`](../src/library.cpp#L2048-L2081)). `state`: `0` = not computed (every existing record), `1` = computed and neutral (grayscale frame), `2` = valid color. A single alpha-0 value would mean "neutral" and "not computed" at the same time, and grayscale videos would be re-analyzed on every launch (§14, E1).
- **Plumbing:** add `uint32_t ambient_rgba` to `ScannedVideoItem` and `ThumbnailUpdate`, and `ambient: color` to `VideoEntry`. Set it in `to_video_entry` and `apply_thumbnail_updates` ([`main.cpp:120-193`](../src/main.cpp#L120-L193)).

### 6.2 `AmbientWash` (Slint)

- A sibling **beneath** the picker content, as the first child of `VideoPicker` after `background: Theme.canvas-bg` ([`video-picker.slint:48`](../ui/components/picker/video-picker.slint#L48)).
- Two radial-gradient rectangles, both `@radial-gradient(circle, wash 0%, transparent 70%)`. The primary is 120% of picker width, centered on the hero, top-left. The secondary is 80%, bottom-right, at half strength.
- `property <color> wash: source.with-alpha(Theme.ambient-strength)` and `animate wash { duration: Theme.motion-ambient; easing: ease-in-out; }`. Only the **color** animates. No opacity, no geometry. This respects mini spec §4.5 rule 2.
- Light mode uses the same mechanism at lower strength (`0.12`), which gives the watercolor tint.

### 6.3 Source priority

`focused card` > `hovered card (after 150 ms dwell)` > `now-playing video (mini active)` > `hero item` > neutral.

- The 150 ms dwell (a `Timer` in `VideoPicker`) stops the wash from flickering when the pointer sweeps across a row.
- **MUST freeze** while `mini-t ∈ (0, 1)` or the corner snap is running. The wash holds its value, so the full-window gradient is not repainted during a morph.
- **MUST** be skipped entirely when `interface.ambient_glow = false` (the `AmbientWash` is not instantiated).

---

## 7. Detached Floating Chrome (P4)

### 7.1 Header rail (Picker and Settings layouts)

```
 ┌──────────────────────────────────────────────────────────────────────────────┐ ← window (radius 12)
 │ ╭──────────────────────────────────────────────────────────────────────────╮ │ ← chrome-inset 8
 │ │ [▤] (Now Playing ›)      ╭ 🔍 Search library            [/] ╮   [Name ▾] [≡] · [–][□][×] │
 │ ╰──────────────────────────────────────────────────────────────────────────╯ │ ← rail 44, radius 22, GlassSurface Chrome
 │ ╭────────╮                                                                    │
```

- `TopBar` ([`top-bar.slint`](../ui/components/top-bar.slint)) keeps its full-width bounds and its window-drag `TouchArea`. In Picker and Settings layouts its `background` becomes `transparent` (today it is the gradient in every mode, [`:58-59`](../ui/components/top-bar.slint#L58-L59)), and a `GlassSurface` rail is drawn inset by `chrome-inset`.
- **Left cluster:** sidebar toggle, then the Now Playing chip ([`:104-127`](../ui/components/top-bar.slint#L104-L127)) restyled as a `Raised` capsule. Its indigo-tinted fill (`popover-item-active`) goes away.
- **Center:** command-style search pill. It is absolutely centered on the **rail**, reusing the settings-search placement ([`:348-350`](../ui/components/top-bar.slint#L348-L350)), at `min(420px, rail.width − left − right − 32px)` wide and 32px tall with a 16px radius. It has a leading search icon, the placeholder `Search library`, and a trailing `KeyCap` from [`settings/keycap.slint`](../ui/components/settings/keycap.slint) that shows the current `FocusSearch` chord from `ShortcutHints`. This replaces the literal `"(/)"` at [`:300`](../ui/components/top-bar.slint#L300). In Settings the same pill shows the settings search, so one component serves both.
- **Remove** the picker `"mpvx"` wordmark ([`:210-218`](../ui/components/top-bar.slint#L210-L218)). The window title still carries the name for the WM and accessibility.
- **Right cluster:** sort capsule (keeps its cycle behavior, [`:307-342`](../ui/components/top-bar.slint#L307-L342)), app menu, a 12px gap (no divider line), then window controls as 32px circles.
- **Focus:** the search pill shows `glass-raised` and `hairline-strong` when focused. The 2px `accent` ring appears only for keyboard-initiated focus (FocusSearch chord or Tab). The current always-indigo focus border ([`:254`](../ui/components/top-bar.slint#L254)) goes away.
- **Player layout:** unchanged (§1).

### 7.2 Content under the chrome

- `main-pane` extends to the top of the window. The first scroll item gets `rail-bottom + 12px` of top padding, so cards and the hero scroll **beneath** the frosted rail. This gives the blur real content. It replaces `padding-top: Theme.top-bar-content-height + 4px` at [`video-picker.slint:52`](../ui/components/picker/video-picker.slint#L52).
- The sidebar starts at `rail-bottom + chrome-inset` and is inset `chrome-inset` from the left and bottom.
- `SettingsView` y-offset ([`app-window.slint:743`](../ui/app-window.slint#L743)) becomes `rail-bottom + chrome-inset`.

### 7.3 Sidebar

- Make it a `GlassSurface` (Chrome). This replaces the hand-built background and border at [`sidebar.slint:71-72`](../ui/components/picker/sidebar.slint#L71-L72).
- **Remove both divider lines** ([`:104-108`](../ui/components/picker/sidebar.slint#L104-L108), [`:200-204`](../ui/components/picker/sidebar.slint#L200-L204)). Group with 16px vertical rhythm and the existing `FOLDERS` label instead.
- Footer actions become ghost capsules (`glass-hover` on hover, transparent at rest).
- The width animation ([`:75`](../ui/components/picker/sidebar.slint#L75)) would resize a blurred surface, which breaks §5.2.2. While `width` animates, `backdrop-blur` MUST be 0 and the fill MUST switch to `glass-chrome-solid`. Blur returns when the animation settles.

---

## 8. Tactile Micro-Interactions (P5)

### 8.1 Active state = elevation, not accent

A selected or active control is shown by:
1. fill stepping up from transparent to `glass-raised`
2. `hairline-strong` outer edge plus `specular-strong` inner edge
3. icon and text going from `*-muted`/`secondary` to `primary`, with label weight 500 → 600

**Removed:** the indigo tint, the 3px indigo indicator bars, and indigo icon colorize on sidebar rows (§2.4 evidence), the Now Playing chip, and `settings-rail.slint` rows ([`settings-rail.slint:27, 40`](../ui/components/settings/settings-rail.slint#L27-L40)).

### 8.2 Feedback timing

| Interaction | Response |
|---|---|
| Hover enter/leave | fill/hairline over `motion-fast` |
| Press | `transform-scale: 0.97` over `motion-press`; release springs back over `motion-base` |
| Selection change | fill/specular over `motion-base`; no layout shift (weight change MUST NOT change row height) |
| Toggle (`toggle-switch.slint`) | thumb travel `motion-base` (unchanged), track `accent` (allowed, §8.3) |

`IconButton` ([`icon-button.slint:35-41`](../ui/components/icon-button.slint#L35-L41)) gains the press scale. All literal durations in the picker and chrome (120/140/150/160/200ms) MUST switch to the motion tokens.

### 8.3 Where accent is still allowed

Keyboard focus rings, toggle "on" tracks, text links ("Choose a folder in Settings…", [`video-picker.slint:133`](../ui/components/picker/video-picker.slint#L133)), key-capture state in Keybinds, and the toast action. Nothing else. Saturated color is left to the artwork.

---

## 9. Edge-Diffused Hero Stage (P6)

### 9.1 Placement and visibility

- New `ui/components/picker/hero-stage.slint`. It is the first child of the mixed Home column (`mixed-col`, [`video-picker.slint:188-196`](../ui/components/picker/video-picker.slint#L188-L196)), above Continue Watching.
- **Shown when:** `active-nav-kind == Home`, `search-query == ""`, and a candidate exists. A search query collapses it (height to 0 over `motion-view`) so results come straight up.
- **Candidate ("Up Next"):** `continue_watching[0]`, which is already sorted by `last_watched_at` desc ([`library.cpp:3151-3154`](../src/library.cpp#L3151-L3154)). If there is none, the newest direct video by mtime. The candidate is **excluded** from the Continue Watching shelf below so it does not appear twice.
- **Size:** the box is **aspect-locked** at 2.39:1 (cinemascope): `width = min(main-pane width, 1052px)`, `height = width / 2.39`, left-aligned. Do not clamp the height on its own. With a clamped height the box aspect changes with window width, `image-fit: cover` crops the image, and the crop cuts through the baked feather from §9.2 and leaves a hard edge. On windows wider than 1052px the feathered right edge dissolves into canvas, so the leftover space looks intentional.

### 9.2 Edge diffusion

Slint images have no alpha masks, and a gradient painted in `canvas-bg` over the image would hide the ambient wash beneath it. So the **fade is baked into the pixels**:

- A new **hero still** job generates a frame for the candidate only, using the same extraction path as thumbnails (embedded cover, then 10% seek). It is center-cropped in C++ to **1280×536** (2.39:1), cached as `<key>.mpxh` using the MPXT layout with `format = 5`, and displayed with `image-fit: fill`. Because the image aspect matches the box exactly, no crop ever removes the feather.
- The job is **not** tied to `nav_epoch_`. Thumbnail jobs are dropped when the epoch changes ([`library.cpp:3300-3302`](../src/library.cpp#L3300-L3302)), so a quick Home → Folder → Home trip would cancel the still forever. Hero jobs are keyed by `cache_key`, and are cancelled only when the candidate changes.
- During generation, C++ multiplies alpha by a feathered mask: left 0→1 over 28%, right 1→0 over 10%, top 1→0 over 8%, bottom 1→0 over 40%. Each edge uses a smoothstep curve. The image then dissolves into whatever is beneath (canvas plus ambient wash) in both modes, with no runtime cost.
- Until the still is ready, show the 320×180 thumbnail with the same mask applied at load. It looks soft but intentional, and swaps in when the still arrives.

### 9.3 Overlay content (bottom-left, 32px inset)

| Element | Style |
|---|---|
| Eyebrow | `UP NEXT` or `CONTINUE WATCHING`, 11px/600, letter-spacing 1px, `text-muted` |
| Title | Parsed show title (§10.3), 30px/650, `text-primary`, max 2 lines |
| Episode line | `S2 · E5 · The Long Night`, 14px/500, `text-secondary` |
| Badges | §10.4 badge row (resolution, codec, duration) |
| Resume pill | `GlassSurface` Chrome with blur, 40px tall, radius 20. `▶ Resume · 23:10 left`, or `▶ Play` when there is no progress. Primary keyboard focus stop on Home |
| Secondary | Ghost capsule `Play from start`, only when progress > 0 |
| Progress | 2px `media-track/fill` line under the badges |

In light mode, text sits on the baked bottom fade, which is mostly alabaster, so it stays legible without a scrim. Phase 5 MUST check contrast against the brightest test frame (§13).

The resume pill calls the existing `video-clicked(path, resume)` callback. The resume rule is the one in [`video-card.slint:185`](../ui/components/picker/video-card.slint#L185) (0.05 ≤ progress < 0.95, not watched).

---

## 10. Concentric Framed Media Cards (P7)

### 10.1 Structure

```
╭──────────────────────────╮  ← GlassSurface Card, radius 14, pad 6
│ ╭──────────────────────╮ │
│ │      thumbnail       │ │  ← radius 8 (= 14 − 6), clip
│ │ ▔▔▔▔▔▔▔▔▔▔▔▔▔ (prog) │ │
│ ╰──────────────────────╯ │
│  Show Title              │  13px/600 primary, 1 line, elide
│  S1 · E2 — Pilot         │  11px/500 secondary, 1 line (omitted for non-episodic)
│  [4K] [HEVC] [42:10]     │  badge row
╰──────────────────────────╯
```

- **Concentric rule (normative):** for any surface nested in another, `inner-radius = outer-radius − padding`. This applies to card → thumbnail, rail → search pill, and rail → window controls. Tokens encode it (§4.4) and nothing hard-codes a nested radius.
- **Single height source:** add `public pure function card-height(w: length) -> length` to `Theme`, returning `2*card-pad + (w − 2*card-pad) * 9/16 + card-meta-height`. Pure functions in a global compile on 1.19 (verified). Every magic offset listed in §2.5 MUST use it.
- Grid gap becomes `card-gap` (20px). Column count and card width come from the grid model in §10.7, never from local constants.

### 10.2 Thumbnail overlays

- **Keep:** progress line (now `media-fill`) and the watched check (now a white glyph on `media-chip` with `media-hairline`).
- **Move:** the duration pill ([`video-card.slint:144-160`](../ui/components/picker/video-card.slint#L144-L160)) goes to the badge row, leaving the artwork clean.
- **Replace:** the hover vignette and 44px play disc ([`:66-90`](../ui/components/picker/video-card.slint#L66-L90)) become a 36px `media-chip` disc with `media-hairline` and specular, fading in over `motion-base`. No full-frame darkening, so the art keeps its saturation.
- **Keep:** the `⋯` button ([`:114-141`](../ui/components/picker/video-card.slint#L114-L141)), restyled to `media-chip`.

### 10.3 Title distillation (C++)

Add `ParsedTitle parse_media_title(std::string_view filename)` to [`library.cpp`](../src/library.cpp), next to `normalize_video_title_to`, returning `{show, episode_label, episode_title, year}`. Rules, in order:

1. Strip the extension. Strip leading and trailing `[...]` / `(...)` groups that hold release-group or hash tokens (`[SubsPlease]`, `[A1B2C3D4]`).
2. Find the episode marker: `S\d{1,2}E\d{1,3}`, `\d{1,2}x\d{2,3}`, `Episode \d+`, `EP?\d+`, or an anime-style ` - \d{2,4} `. Text before it is the show, text after it is the candidate episode title.
3. Drop known technical tokens, case-insensitive: resolutions `480p…4320p`, `4K`, `UHD`; codecs `x264`, `x265`, `H.264`, `HEVC`, `AVC`, `AV1`, `VP9`; sources `WEB-DL`, `WEBRip`, `BluRay`, `BDRip`, `REMUX`, `HDTV`; dynamic range `HDR`, `HDR10+`, `DV`, `10bit`; audio `AAC`, `AC3`, `DDP5.1`, `DTS(-HD)?`, `Atmos`, `FLAC`; plus trailing `-GROUP`. Recognized resolution and codec tokens are **kept as hints** for badges (§10.4) when probe data is missing.
4. Treat a four-digit year from 1900 to the current year + 1 as `year` once a show prefix exists. `Blade Runner 2049` stays intact because `2049` is out of range.
5. Apply the existing separator normalization ([`library.cpp:1660-1712`](../src/library.cpp#L1660-L1712)) to each part.
6. If nothing is left, fall back to today's `normalize_video_title` output.

The raw filename MUST stay available as the card's `accessible-description` and tooltip, and in the context menu ("Reveal in file manager").

**Required test vectors** (new `TEST_CASE` in [`tests/test_library.cpp`](../tests/test_library.cpp)):

| Input | show | episode_label | year |
|---|---|---|---|
| `Blade.Runner.2049.2160p.mkv` | `Blade Runner 2049` | — | — |
| `The.Expanse.S02E05.Home.1080p.WEB-DL.x265-GRP.mkv` | `The Expanse` | `S2 · E5` (title `Home`) | — |
| `[SubsPlease] Frieren - 12 (1080p) [A1B2C3D4].mkv` | `Frieren` | `E12` | — |
| `Dune.Part.Two.2024.UHD.BluRay.REMUX.HDR.mkv` | `Dune Part Two` | — | `2024` |
| `01_Introduction_to_C++26.mp4` | `01 Introduction to C++26` | — | — |
| `Version.2.5_Release.webm` | `Version 2.5 Release` | — | — |

The last two keep the current test expectations ([`test_library.cpp:81-88`](../tests/test_library.cpp#L81-L88)).

### 10.4 Technical micro-badges

- **Data:** propagate `width/height` from `MediaIndexRecord` into `ScannedVideoItem` and `ThumbnailUpdate`. A `codec` is read from the EBML `CodecID` (0x86), the ISOBMFF `minf/stbl/stsd` sample entry, or mpv's `track-list` `codec`, and persisted in **`MediaIndexRecord::flags` bits 8–15**. Bit 0 stays "thumbnail on disk" and old records read as Unknown, so the index format version is unchanged (no index v2, no side table).
- **`VideoEntry` additions:** `episode-label: string`, `badges: [string]` (pre-formatted, ordered), `raw-name: string`, `ambient: color`.
- **Formatting (C++):** resolution label from height (`≥2000 → 4K`, `≥1400 → 1440p`, `≥1000 → 1080p`, `≥700 → 720p`, else `SD`); codec label (`hvc1/hev1/V_MPEGH/ISO/HEVC → HEVC`, `avc1 → H.264`, `av01 → AV1`, `vp09 → VP9`); duration `H:MM:SS` / `M:SS`.
- **Style:** height 18px, radius 5px (fits the 8px inner radius concentrically), padding 0 6px, 10px/600, letter-spacing 0.4px, fill `glass-hover`, 1px `hairline`, text `text-muted`. Slint has no `tnum` (§3), so the duration badge MUST use a fixed min-width computed from the widest digit string at that font size. Digits then don't jitter as progress text updates.
- The progress phrase (`23:10 left`) moves to the episode line slot when there is no episode label, otherwise it goes after the badges in `text-muted`.

### 10.5 Spacing

Card-to-card gap is 20px. Shelf header to cards is 12px. Shelf to shelf is 28px. Hero to first shelf is 24px. Section titles go up to 17px/650 (from 15px/600, [`shelf-row.slint:32`](../ui/components/picker/shelf-row.slint#L32)) to match the editorial hero typography.

### 10.6 Hover and focus lift (P8)

When a card is hovered **or** keyboard-focused (`raised = true`):

| Property | Rest → Raised |
|---|---|
| Card y | `0 → −2px` (translation only, over `motion-base`) |
| Backing | `glass-card → glass-card-raised` |
| Outer hairline | `hairline → hairline-strong` |
| Specular | `specular → specular-strong` |
| Shadow | none → `drop-shadow-blur: 18px; offset-y: 8px; color: lift-shadow` |
| Ambient | wash shifts toward `entry.ambient` (§6.3) |
| Thumbnail scale | **removed** (was 1.035, [`video-card.slint:56`](../ui/components/picker/video-card.slint#L56)) |

**Shadow rule:** at most **one** card has a shadow at any time (the focused one, else the hovered one). Its blur radius is constant and only its color and alpha animate. This stays within the keycap precedent (no N blurred shadows) and mini spec §4.5 rule 3 (size never changes).

### 10.7 Grid column model (fixes column drift)

**Evidence.** These values were computed from the live formulas at [`video-picker.slint:53-56, 75-76, 84-85`](../ui/components/picker/video-picker.slint#L53-L85):

| Window | Sidebar | Cols | Card w | Row slack (+) / overflow (−) |
|---|---|---|---|---|
| 640 | open | 2 | 180.0 | **−30px** (second card clipped) |
| 660 | open | 2 | 180.0 | **−10px** |
| 700 | open | 2 | 191.0 | +8px |
| 1280 | open → closed | **4 → 5** | 232.5 → 233.6 | +8px |
| 1920 | open | 6 | 256.3 | +8px |

Five defects stack:

| # | Defect | Evidence |
|---|---|---|
| D1 | **Two column counts.** Slint sizes cards with its own `computed-cols`, and C++ chunks rows with `grid_columns_`. C++ echoes its value back through `grid-columns` ([`main.cpp:153`](../src/main.cpp#L153)), but Slint **never reads it**: it is declared at [`video-picker.slint:24`](../ui/components/picker/video-picker.slint#L24) and used nowhere. Until C++ handles the deferred `changed computed-cols` callback ([`video-picker.slint:78-80`](../ui/components/picker/video-picker.slint#L78-L80) → [`main.cpp:1162-1164`](../src/main.cpp#L1162-L1164)), rows hold N cards sized for M columns. | |
| D2 | **Mismatched constants.** The column count subtracts 16px, the card width subtracts 24px, and the real row width is `W − 16` (layout padding 8+8). Every row ends 8px short of the right edge, so cards never line up with the right edge of shelf headers or breadcrumbs. | `:75` vs `:76` |
| D3 | **The 180px floor plus the minimum of 2 columns** overflows at small widths. At the 640px minimum window ([`app-window.slint:74`](../ui/app-window.slint#L74)) with the sidebar open, the second card is clipped by 30px. | table above |
| D4 | **A column change rebuilds everything.** `set_grid_columns` calls `apply_snapshot` ([`main.cpp:147-156`](../src/main.cpp#L147-L156)). That rebuilds the sidebar, breadcrumbs, Continue Watching, and **every shelf's inner model** ([`main.cpp:98-117`](../src/main.cpp#L98-L117)), which resets every shelf's horizontal scroll and re-creates every card, even though only direct-video rows depend on the column count. Toggling the sidebar crosses a column threshold at **144 of 193** window widths tested (640–2560px in 10px steps), so the rebuild lands in the middle of the 200ms sidebar animation. A window-resize drag repeats it at every threshold. | |
| D5 | **Scroll position drifts.** The `ListView` keeps `viewport-y` while rows are re-chunked, so the visible items jump. At row 30 with 4 columns the top item is #120. After reflowing to 5 columns the same `viewport-y` shows #150. | |

**Rules:**

- **G1, one source of truth.** Slint computes `requested-cols` and reports it. C++ chunks rows and acknowledges through `grid-columns`. **Card width MUST be computed from the acknowledged `grid-columns`**, never from `requested-cols`. Width and chunking then agree on every frame. During the deferred gap the old count is laid out at the new width, which always fits because width is derived from it.
- **G2, shared pure functions** in `Theme`, fed the **measured** row width (`avail`, the layout's actual inner width) instead of `W − constant`:
  `grid-cols(avail) = clamp(floor((avail + card-gap) / (card-min-w + card-gap)), 1, 8)`
  `card-width(avail, cols) = (avail − (cols − 1) * card-gap) / cols`
  No `max()` floor, so no overflow. `card-min-w = 200px`. The C++ clamp at [`main.cpp:150`](../src/main.cpp#L150) becomes `1..8`.
- **G3, narrow windows.** When the picker area is under 760px, the sidebar becomes an overlay (it floats over the grid and doesn't take its width). This follows the precedent of `settings-rail-collapse-width` ([`settings-view.slint:102`](../ui/components/settings/settings-view.slint#L102)). At the 640px minimum the grid gets 2 columns of about 290px instead of a clipped pair.
- **G4, hysteresis.** `requested-cols` changes only once `avail` is ≥ 12px past the threshold, so a resize jitter or a scrollbar appearing doesn't make it flap.
- **G5, freeze during sidebar motion.** While the sidebar width is animating, `requested-cols` keeps its old value. Cards stretch through G1 (cheap) and a single re-chunk happens after the animation settles.
- **G6, re-chunk only the rows.** A column change calls a new `rechunk_direct_rows()` that rebuilds `direct_rows_model_` and its `key_to_cells_` entries only. Continue Watching and shelves are left alone, since shelves depend on card width but not column count.
- **G7, scroll anchoring.** Before re-chunking, record `anchor = floor(viewport-y / row-h) * old-cols`. After, set `viewport-y = floor(anchor / new-cols) * row-h`. `ListView.viewport-y` is `in-out`, so C++ triggers this through a public Slint function `restore-grid-anchor(int)`.
- **G8, alignment.** Shelf `content-width` ([`shelf-row.slint:95`](../ui/components/picker/shelf-row.slint#L95)) uses `n * card-w + (n − 1) * card-gap` (no trailing gap), so the last card's right edge lines up with grid rows and headers.

---

## 11. Keyboard Navigation (P8)

### 11.1 Keymap additions ([`keymap.hpp:334`](../include/mpvx/keymap.hpp#L334), `Group::Library`, `Ctx::Picker`)

| Action | Default chord(s) | Behavior |
|---|---|---|
| `FocusLeft` / `FocusRight` | `Left` / `Right` | Move within a row or shelf. Wraps to prev/next row in the grid, clamps in shelves |
| `FocusUp` / `FocusDown` | `Up` / `Down` | Move between rows and shelves, keeping the nearest column by x-center |
| `ActivateFocused` | `Enter` | Same as card click (resume rule unchanged) |
| `FocusedMenu` | `Shift+F10` | Opens the context menu anchored to the focused card. (`Menu` is not in the chord parser's key table.) |
| `FocusUpNext` | `Home` | Focus the hero resume pill or the first card |

These chords are free in `Ctx::Picker`, since arrows are bound only in `Ctx::Player` ([`keymap.hpp:315-319`](../include/mpvx/keymap.hpp#L315-L319)). Contexts resolve in the order Mini → Picker ([`keymap.hpp:506`](../include/mpvx/keymap.hpp#L506)), so the implementation MUST check that no `Ctx::Mini` action claims these chords. The existing mini conflict rule ([`keymap.hpp:279`](../include/mpvx/keymap.hpp#L279)) covers new defaults automatically.

### 11.2 Focus model

- C++ owns `(section, id)`, where section is hero, Continue Watching, the grid, or a shelf's `folder-path`. It publishes `in property <string> focused-section` and `in property <string> focused-id` on `VideoPicker`, and each card container passes its own section key down. Cards compute `raised: hovered || (section == focused-section && entry.id == focused-id)`. **The id alone is not unique:** Continue Watching items are copies of items that stay in their grid or shelf ([`library.cpp:3138-3150`](../src/library.cpp#L3138-L3150)), so focusing by id alone would lift two cards. Focus never rewrites model rows, which keeps the fine-grained `set_row_data` path from [`main.cpp:120-145`](../src/main.cpp#L120-L145) intact.
- After every snapshot (§14, E8), C++ re-resolves focus by `(section, id)`. If the item is gone, focus moves to the same index, clamped, in the same section. If the section is gone, focus is cleared.
- Up and Down into a shelf need the shelf's scroll offset, which only Slint knows. Each `ShelfRow` reports `first-visible-changed(folder-path, int)` from `changed viewport-x` (an integer index, so it fires only when the index changes). C++ maps "same visual column" to `first-visible + column`.
- Focus starts on the first arrow key press, so mouse users never see a ring. Moving the pointer over a different card **does not** steal focus, but the hovered card also lifts. Clicking a card moves focus to it.
- Auto-scroll: the picker scrolls the focused card into view with a 24px margin, setting `viewport-y` on the mixed `Flickable` and the row index on the `ListView` and `viewport-x` on shelf `Flickable`s ([`shelf-row.slint:92`](../ui/components/picker/shelf-row.slint#L92)). The scroll is instant: animating `content-y` would also lag user flicks.
- A focused card shows the 2px `accent` ring *outside* its hairline (radius = 14 + 3). This is the one place accent appears on a card, because keyboard users need it.
- Search, navigation, and sort changes reset focus to none.

---

## 12. Floating HUD Mini Player (P9)

Today the mini player already has hover-revealed controls ([`mini-overlay.slint:118-156`](../ui/components/mini-overlay.slint#L118-L156)), a settled-only shadow ([`app-window.slint:635-637`](../ui/app-window.slint#L635-L637)), and settled-only chrome ([`app-window.slint:654`](../ui/app-window.slint#L654)). Changes:

| Element | Current | New |
|---|---|---|
| Tile radius | `card-radius` 10px ([`app-window.slint:627`](../ui/app-window.slint#L627)) | `card-radius-outer` 14px, same as cards |
| Ring | flat 1px `card-border`/`-hover` ([`mini-overlay.slint:176-185`](../ui/components/mini-overlay.slint#L176-L185)) | `media-hairline` outer + `specular` inner (`inner-shadow`, static, drawn only when settled) |
| Drag/snap ring | indigo `#818cf8d9` / `#818cf880` ([`:179-180`](../ui/components/mini-overlay.slint#L179-L180)) | `hairline-strong` + `specular-strong`; lift via the existing drag shadow (offset 14px). No indigo |
| Corner guides | indigo target ([`mini-corner-guides.slint:7-36`](../ui/components/mini-corner-guides.slint#L7-L36)) | Neutral `GlassSurface` Chrome slots; target uses `glass-raised` + `hairline-strong`. Reticle dot white |
| Controls | bare `IconButton`s over a full scrim | `media-chip` capsule chips with specular (blur subject to §5.2.3); scrim becomes a bottom-weighted `hud-gradient-bottom` crop so the center of the frame stays clear |
| Bottom strip (new, hover) | none | Title (12px/600, elide) + `12:04 / 42:10` on the gradient, the same pattern as the main controls bar |
| Progress | indigo `progress-fill` ([`:171`](../ui/components/mini-overlay.slint#L171)) | `media-fill` white, 2px; 3px on hover |
| Pill | `popover-bg` + `popover-border` ([`mini-pill.slint:18-20`](../ui/components/mini-pill.slint#L18-L20)) | `GlassSurface` Chrome (theme-following, blurred) |

All mini spec §4.5 rules still apply. The specular `inner-shadow` and any blur are instantiated only under `mini-chrome-visible`, so nothing new is composited during shrink, expand, or collapse.

---

## 13. Accessibility Requirements

1. **Contrast:** text below 18px MUST reach ≥ 4.5:1, and larger text ≥ 3:1. Measure against `glass-chrome-solid` and `canvas-bg` in both modes, **and** against `canvas-bg` blended with the wash at `ambient-strength` using the most saturated allowed ambient color (L 0.70, C 0.14).
2. **Focus visibility:** every keyboard focus stop shows the 2px `accent` ring (≥ 3:1 against adjacent colors in both modes, which is why light mode uses `#4f46e5`).
3. **Reduce transparency** (§4.1) removes all blur and ambient-dependent legibility. Ambient glow can be turned off on its own.
4. **Accessible names:** cards keep `accessible-role: button` ([`video-card.slint:17`](../ui/components/picker/video-card.slint#L17)), with label `"{show}, {episode_label}"` and description `"{badges joined}, {progress phrase}. File: {raw-name}"`.
5. Motion is decorative, and no information is carried by animation alone.

---

## 14. C++ ↔ Slint Plumbing Edge Cases

Each item names the failure, the evidence, and the rule that prevents it. IDs are referenced elsewhere in the spec.

### 14.1 Persistence and threads

| ID | Edge case | Rule |
|---|---|---|
| E1 | With alpha as the only flag, a neutral (grayscale) ambient result looks exactly like "never computed", so it is recomputed on every load. | Use a 3-state byte (§6.1). |
| E2 | A lazily computed ambient for an already-cached thumbnail is lost on exit unless the index is flushed. Today a flush is scheduled only after a *fresh* generation ([`library.cpp:3313-3324`](../src/library.cpp#L3313-L3324)). | The cache-load path ([`library.cpp:3244`](../src/library.cpp#L3244), worker thread, OK for compute) MUST set `index_dirty_` under `state_mutex_` and `pending_index_flush_` under `cmd_mutex_`, as the generate path does. Batch: at most one flush per 2 s of lazy fills. |
| E3 | Downgrade safety: an older build reads and rewrites the index. | Safe. Records are copied raw, and the old code never touches `reserved`, so the value survives a round trip. Codec persistence (§10.4) needs index v2. v1 readers MUST reject v2 by `version` and rebuild, never misread it. |
| E4 | Hero still jobs get starved or cancelled by thumbnail traffic. | Separate single-slot queue with priority over thumbnails. Keyed by `cache_key`, not epoch (§9.2). |

### 14.2 Model and update flow

| ID | Edge case | Rule |
|---|---|---|
| E5 | Duplicate ids across sections (Continue Watching copies, [`library.cpp:3138-3150`](../src/library.cpp#L3138-L3150)). | Focus is keyed by `(section, id)` (§11.2). `key_to_cells_` already maps one key to many cells ([`main.cpp:229`](../src/main.cpp#L229)), so thumbnail and ambient updates reach every copy. |
| E6 | If the hero is a plain struct property, it misses thumbnail and duration updates: `apply_thumbnail_updates` only walks `key_to_cells_` ([`main.cpp:127-144`](../src/main.cpp#L127-L144)). | The hero is a 1-row `VectorModel<VideoEntry>` registered in `key_to_cells_` like any other cell. Removing the hero item from Continue Watching (§9.1) happens in C++ **before** indices are assigned, so cell indices stay correct. |
| E7 | Hero churn. Playback updates `last_watched_at`, a new snapshot reorders Continue Watching, and the hero swaps while the user is browsing, often with the mini player running. | Pin the candidate per Home visit; returning from the player starts a new visit. Swap only on nav change or that return, or when the pinned item becomes watched (≥ 0.95), and never while the hero is hovered or focused. Swaps crossfade over `motion-view`. |
| E8 | Every snapshot re-creates all card instances (new inner models per shelf and per row, [`main.cpp:98-117, 200-215`](../src/main.cpp#L98-L117)). Hover, lift, shelf scroll, and focus are lost. If ambient or focus state holds a reference to a card, it now points at a destroyed card. | Picker-level state stores **values** (`id`, `section`, `color`) in `VideoPicker`, never element references. Re-resolve after each snapshot. Shelf `viewport-x` is cached in C++ per `folder-path` (from E-shelf callbacks, §11.2) and restored after a rebuild. |
| E9 | The virtualized `ListView` destroys the hovered card when it scrolls out. Slint has no destruction callback, so `hover(false)` never arrives and the wash and lift stay on a card that no longer exists. | Clear `hovered-id` on `changed viewport-y` of the `ListView` or mixed `Flickable`, and when the pointer leaves `main-pane`. The dwell timer (§6.3) re-establishes hover after scrolling stops. |
| E10 | The thumbnail (and its ambient color) arrives *while* the card is hovered. A color captured at hover time stays neutral. | The card re-emits `ambient-source(id, color)` from `changed entry.ambient` while `hovered`. |
| E11 | `badges: [string]` inside `VideoEntry` puts a `shared_ptr<VectorModel>` in every entry. That's one allocation per card per snapshot, tens of thousands for big folders, and `set_row_data` on a thumbnail update copies the struct but leaves the badge model stale. | Use **fixed string fields** (`res-label`, `codec-label`) instead of a model. Duration already lives in `duration-text`. `ThumbnailUpdate` gains `width/height/codec` so badges can be filled when probing finishes (same path as `duration_text`, [`main.cpp:139-142`](../src/main.cpp#L139-L142)). |
| E12 | Title parsing versus search. Search matches the raw filename and path ([`library.cpp:2855`](../src/library.cpp#L2855)), so `x265` or `2160p` still find files whose parsed titles hide those tokens. That's good. But a query typed the way the card reads (`S2 E5`) finds nothing. | Also match the parsed `show` and `episode_label`. `parse_media_title` writes into the `StringArena` with no per-item heap allocation, like `normalize_video_title_to`. |

### 14.3 Theme and renderer

| ID | Edge case | Rule |
|---|---|---|
| E13 | A dark → light flash at startup if Theme inputs are applied after the first frame. | Config loads before `MainWindow::create()` ([`main.cpp:527, 539`](../src/main.cpp#L527)). Set `Theme.appearance` and `reduce-transparency` right after `create()`, before `run()`. `render-tier` stays `unknown` until first-frame confirmation (§3.2) ([`main.cpp:1253`](../src/main.cpp#L1253)). |
| E14 | In System mode, the OS can switch light or dark at runtime. Whether winit on Wayland forwards the portal's color-scheme change to `Palette.color-scheme` is **unverified**. | Phase 1 test: toggle the desktop color scheme with the app running. If nothing happens, C++ watches `org.freedesktop.appearance color-scheme` and forces the mode. |
| E15 | A theme switch animates per-surface colors over `motion-base`, but brush tokens (`hud-gradient-*`, the ambient radial gradient) switch instantly. Mixed timing makes the switch look torn. | Theme switches suppress color animations for one frame: `Theme.switching` is true for 1 frame and multiplies durations by 0. The switch is an instant cut. |
| E16 | The renderer is chosen at runtime (`SLINT_BACKEND`, or the backend's fallback chain when the GPU is unavailable). On software, blur and inner shadow silently do nothing (§3.1). The public C++ API cannot ask which renderer is active. | **Resolved by §3.2.** mpvx picks the renderer itself (Skia → FemtoVG → software, with a crash sentinel) and detects the tier through `set_rendering_notifier`: rejected = Slint software; accepted with `RenderingSetup` = GPU; accepted with no setup = Skia CPU. No pixel readback is needed. `Theme.render-tier` starts `unknown` (solid chrome) and changes once, at first-frame confirmation. The change MUST be an instant cut (E15 rule) so glass doesn't fade in one surface at a time. |
| E17 | Blurred surfaces in the hit path. Content now scrolls beneath the rail (§7.2), but `TopBar` keeps a full-width `TouchArea` ([`top-bar.slint:61-67`](../ui/components/top-bar.slint#L61-L67)). The wheel over the rail strip doesn't scroll the grid, and a click on a card peeking under the 8px inset strip lands on the TopBar. | `TopBar` hit-testing shrinks to the rail plus the inset strip (window drag stays there). Wheel events over the rail are forwarded to the picker's scroll via `scroll-event` returning `reject`. |

### 14.4 Layout branches

| ID | Edge case | Rule |
|---|---|---|
| E18 | **The hero would never show in one Home case.** With no Continue Watching items and no shelves, Home uses the `ListView` branch ([`video-picker.slint:147-149`](../ui/components/picker/video-picker.slint#L147-L149)), and the hero lives only in the mixed `Flickable` branch. The fallback candidate (newest direct video) is exactly that case. | Add `hero-visible` to the mixed-branch condition at [`video-picker.slint:182-183`](../ui/components/picker/video-picker.slint#L182-L183) and remove it from the `ListView` condition. |
| E19 | The hero collapsing on search changes `content-height` on every frame, and `viewport-y` gets clamped mid-animation (visible jitter). | On a search change, set `viewport-y = 0` first, then collapse. |
| E20 | New top margins (`rail-bottom`) feed `corner-y` and `nearest-corner` ([`app-window.slint:377-391`](../ui/app-window.slint#L377-L391)). The snap midpoint moves by about 4px. | The mini tests read tokens (§4.4). Add one test that drops the tile exactly at the old and new midpoints. |

---

## 15. Performance Budget

| Rule | Limit |
|---|---|
| Blurred surfaces on screen | ≤ 6 (rail, sidebar, ≤ 1 popover, toast, pill or hero pill, mini chips) |
| Blurred shadows on screen | ≤ 2 (lifted card + mini tile) |
| Full-window repaints from ambient | only during the 600ms shift, frozen during morphs |
| Picker scroll at 8 columns, 1080p window | ≥ 60 fps on the default renderer, with blur on and with blur off |
| Mini tile overlay cost | < 2 ms/frame added (§5.2.3) |

Measure with `SLINT_DEBUG_PERFORMANCE=refresh_full_speed,overlay` in Phase 0 and again after each phase. Record the numbers in this document.

---

## 16. Implementation Plan

| Phase | Deliverable | Main files |
|---|---|---|
| **0. Spike + renderer policy** | Support and fallback behavior already verified (§3.1, §3.2). Deliver: the §3.2 selection, crash sentinel, re-exec guard, and tier detection; perf baselines for `gpu` and `cpu-skia` with blur on and off (decides `cpu-blur-allowed`); a System-mode switch test (E14) | `src/main.cpp`, `include/mpvx/config.hpp` (`RendererState`), `src/app/settings_controller.cpp` (About diagnostics) |
| **1. Tokens** | §4 tokens, `appearance`/`ambient_glow`/`reduce_transparency` config, Theme mode inputs, migrate 43 literals, CI grep | `ui/theme.slint`, `include/mpvx/config.hpp`, `src/app/settings_controller.cpp`, all `ui/**/*.slint` |
| **2. Glass + chrome** | `GlassSurface`; header rail; sidebar; popovers, toast, context menu; active-state = elevation | `ui/components/glass-surface.slint`, `top-bar.slint`, `picker/sidebar.slint`, `popovers.slint`, `app-window.slint`, `settings/settings-rail.slint` |
| **3. Cards** | Concentric card, `card-height()`, badges, title parser, width/height/codec plumbing | `picker/video-card.slint`, `picker/video-picker.slint`, `picker/shelf-row.slint`, `src/library.cpp`, `include/mpvx/library.hpp`, `src/main.cpp` |
| **4. Ambient** | Extraction, persistence in `reserved`, `AmbientWash`, source priority, morph freeze | `src/library.cpp`, `ui/components/picker/ambient-wash.slint`, `video-picker.slint` |
| **5. Hero** | Hero still job + baked feather, `HeroStage`, candidate selection and dedupe | `src/library.cpp`, `ui/components/picker/hero-stage.slint` |
| **6. Focus** | Keymap actions, focus model, auto-scroll, lift on focus | `include/mpvx/keymap.hpp`, `src/app/key_controller.cpp`, picker components |
| **7. Mini HUD** | §12 | `mini-overlay.slint`, `mini-pill.slint`, `mini-corner-guides.slint`, `app-window.slint` |

Each phase ships on its own and leaves the app consistent. Phase 1 alone delivers working light mode.

---

## 17. Test Plan

| Area | Test | File |
|---|---|---|
| Title parsing | §10.3 vector table | `tests/test_library.cpp` |
| Ambient extraction | solid-color buffer → that color (within ΔE 2); grayscale → alpha 0; letterboxed frame ignores bars; `reserved` round-trip | `tests/test_library.cpp` |
| Hero still | feather mask: corner alpha 0, center alpha 255, monotonic along each edge | `tests/test_library.cpp` |
| Config | `appearance`, `ambient_glow`, `reduce_transparency` defaults and TOML round-trip | `tests/test_config.cpp` |
| Theme | setting `Theme.appearance` flips `canvas-bg`; `render-tier` 0 or 3, or 2 without `cpu-blur-allowed` → chrome uses solid fill; tier 2 → `animate-ambient` false | `tests/test_picker_ui.cpp` |
| Card geometry | `Theme.card-height(w)` equals the rendered card height in grid and shelf | `tests/test_picker_ui.cpp` |
| Hero visibility | shown on Home with candidate; hidden on search, on non-Home nav, with no candidate; candidate excluded from shelf | `tests/test_picker_ui.cpp` |
| Focus nav | arrows move `focused-id` across grid and shelves; Enter fires `video-clicked` with the correct resume flag; search resets focus | `tests/test_picker_ui.cpp`, `tests/test_keymap.cpp` |
| Mini | existing suite passes with token-derived top margins; drag ring no longer uses accent | `tests/test_mini_player_ui.cpp` |
| Lint | no hex literals outside `theme.slint`; no element with both `inner-shadow-*` and `border-width` (§5.1) | CI script |
| Grid geometry | for window widths 640–2560 × sidebar open/closed: `cols * card-w + (cols − 1) * gap == avail` (no slack, no overflow); toggling the sidebar triggers ≤ 1 re-chunk, and only after the animation settles; shelf scroll survives a column change; scroll anchor keeps the first visible item | `tests/test_picker_ui.cpp` |
| Focus uniqueness | an item in both Continue Watching and a shelf: focusing one lifts exactly one card | `tests/test_picker_ui.cpp` |
| Hero branch | Home with no Continue Watching and no shelves still shows the hero (E18) | `tests/test_picker_ui.cpp` |
| Ambient state byte | grayscale → state 1 and never recomputed; legacy 0 → computed once, then flushed (E1, E2) | `tests/test_library.cpp` |
| Render probe | §3.1 scene rendered via `take_snapshot()` on `winit-skia` and `winit-femtovg`: hairline row red, specular row green, stripes blurred. Needs a display, so it runs as a manual or display-equipped CI job, not under the testing backend | `scripts/render-probe/` |
| Renderer policy (unit) | pure `choose_renderer(RendererState, env, version_key)`: fresh → Skia; `pending=skia` → FemtoVG; `pending=femtovg` → software; `pending=software` → software; version change → Skia; `SLINT_BACKEND` set → no selection | `tests/test_config.cpp` |
| Renderer policy (integration) | the §3.2 no-GPU environment: mpvx starts, lands on `cpu-skia`, does **not** try FemtoVG, About shows `Skia (CPU)`. A forced Skia abort (debug hook `MPVX_TEST_ABORT_IN=skia`) re-execs into FemtoVG with one flicker; aborting both lands on software | `scripts/render-probe/` (display job) |
| State round-trip | `renderer` survives the exit-time state write ([`main.cpp:1261`](../src/main.cpp#L1261)) | `tests/test_config.cpp` |

---

## 18. Open Questions

1. ~~Renderer choice~~ **Decided 2026-11-21:** pin Skia, fall back to FemtoVG before software (§3.2). Still open: should `cpu-skia` get blur on small surfaces only (pill, popovers) if the Phase 0 numbers forbid it on the rail and sidebar?
2. ~~Codec persistence~~ **Resolved:** `MediaIndexRecord::flags` bits 8–15 (§10.4).
3. **Hero still cost:** generating one 1280×720 frame per Home visit is cheap. Should Continue Watching items also prefetch stills so the hero swaps instantly after the user finishes an episode?
4. **Episodic grouping:** once titles are parsed, should shelves group episodes by show (one card per show, showing the next episode)? Not covered here, and it would change the Video Picker spec.

---

## 19. Implementation Notes (2026-11-21)

| Area | Where | Notes |
|---|---|---|
| Renderer policy | `src/app/renderer_policy.{hpp,cpp}`, `RendererState` in `include/mpvx/config.hpp` | Skia → FemtoVG → software with the crash sentinel, re-exec guard (`MPVX_RENDERER_REEXEC`, max 2) and notifier-based tier detection. A clean exit counts as confirmation, so quitting within the 1.5 s fallback window does not demote. `MPVX_TEST_ABORT_IN=<renderer>` (debug builds) simulates a renderer crash. |
| Tokens | `ui/theme.slint` | Every color binds on `dark`. Legacy names are aliases, so untouched components follow both polarities. `Theme.switching` gives the one-frame cut (§14 E15), reset by a timer in `app-window.slint`. |
| Glass | `ui/components/glass-surface.slint` | Hairline on the element, specular on an inset child (§3.1). Used by the rail, sidebar, settings rail, popovers, context menu, toast, cards, hero pill, mini chips, pill and corner guides. |
| Media metadata | `include/mpvx/media_meta.hpp`, `src/media_meta.cpp` | Title distillation, codec / resolution labels, OKLab ambient extraction, hero feather. Pure functions, unit-tested in `tests/test_media_meta.cpp`. |
| Library plumbing | `src/library.cpp` | Codec probe (Matroska / MP4 / mpv), index flags, lazy ambient with a 2 s flush batch, hero still job on the thumbnail worker (single slot, not epoch-bound), `.mpxh` cache. `attach_media_meta` always runs before `outbox_mutex_` is taken. |
| Picker | `ui/components/picker/*.slint`, `PickerUiController` in `src/main.cpp` | Grid model G1–G8, hero pinning and dedupe, focus by (section, id), now-playing ambient. Before the full still arrives, the hero uses a 640×268 feathered crop of the thumbnail. |
| Lint | `scripts/lint-ui.py` | No hex outside `theme.slint`; no `inner-shadow-*` together with `border-width`. |
| Debug snapshot | `MPVX_DEBUG_SNAPSHOT=<file.ppm>` (debug builds) | Writes a window snapshot after `MPVX_DEBUG_SNAPSHOT_MS` (default 3000 ms) and quits with `MPVX_DEBUG_SNAPSHOT_QUIT`. |

### 19.1 Design revision (2026-11-21, after first review)

| Change | Supersedes | Reason |
|---|---|---|
| Technical metadata is unboxed text joined with ` · ` (`Theme.dot-join`). The `Badge` component is gone. | §10.4 badge style | Boxed metadata looked like the clickable pills next to it (false affordance in light mode). |
| Card: runtime chip back on the thumbnail (bottom-right, `media-chip`), then two lines: title and a muted subline `S01E03 · 1080p · HEVC`. `card-meta-height` 48px. | §10.1 three-line layout, §10.2 "move duration" | Runtime sits where the eye scans for it, and the text below collapses to two crisp lines. |
| Episode code is compact `S01E03` / `E12` (`VideoEntry.episode-code`); the hero line is `S01E03 · Title`. | §10.3 `S2 · E5` | Middle dots inside the code read ambiguously in a ` · ` subline. |
| Parser: a `.` is a decimal point only inside a pure number, so `S01E03.1080p` and `DDP5.1` split. | §10.3 rule 5 | `.1080p` leaked into titles. |
| Hero is a **framed glass stage**: full-width rounded frame (16px), still cropped to fit, bottom-left `hero-scrim`, hairline + specular drawn above the image, text and buttons in media tokens. No feather; `.mpxh` format 6. | §9.2 baked feather, §9.3 theme text | Feathering a dark frame into the light canvas made a smudge, and the eyebrow sat on the dark fade. |
| No breadcrumb header on Home. | §7.2 | The sidebar already names Home; the header pushed the stage down. |
| Ambient wash wider and stronger (strength 0.40 dark / 0.24 light, a 1.5× radius centred on the stage). | §6.2 | Both canvases read as flat slabs. |
| Light chrome fill `#ffffffc7`, hairline `#1c19171f`, constant rail shadow (`rail-shadow`). | §4.2 light values | The rail disappeared into the paper. |
| Grid capped at 5 columns, `card-min-w` 240px. | §10.7 G2 (cap 8, 200px) | Thumbnails were too small on wide screens. |
| Mini tile: outline (hairline + specular) during the morph, deeper shadow (32px blur, 12px offset), and the rounded-clip fix from §3.1 finding 4. | §12 | The tile rendered with square corners and read as flush against the grid. |

### 19.2 One surface system (2026-11-21, second review)

| Change | Supersedes | Reason |
|---|---|---|
| **Spatial bleed** replaces the single-color wash. `compute_bleed` box-downsamples the thumbnail to a 32×18 grid, applies a two-pass `[1 4 6 4 1]` Gaussian, lifts it in OKLab (L clamped to 0.32–0.65, chroma ×1.4, cap 0.22), then upsamples it bilinearly to 128×72. It runs on the worker (`attach_media_meta`) and arrives as `VideoEntry.bleed`. Slint draws it full-width behind the stage, rail and sidebar as two crossfading `Image` layers (`bleed-strength` 0.62 dark / 0.20 light) with a bottom fade into the canvas. | §6.1 averaged color as the visible effect, §6.2 radial wash | Averaging a dark frame gave a color a few RGB steps from black, so the effect was invisible. The 128×72 output avoids the visible cells the renderer shows when it magnifies a 32×18 texture. |
| **Full-bleed stage**: from the window top (behind the rail) to the right edge, no frame or border. The still is feathered left 30% and bottom 38% (`apply_edge_feather`, `.mpxh` format 7), drawn with `image-fit: contain` aligned top-right so the feathered edges always end where the image ends, at any window aspect. A radial, canvas-colored scrim under the type; theme text; one metadata line (`S01E03 · Title · 1080p · HEVC · 41:53`). | §19.1 framed glass stage | The frame boxed the image in; the stage should dissolve into the bleed, and the rail's blur needs image color beneath it. |
| **Neutral translucent chrome**: dark `glass-chrome` `#0e0f1380`. Without blur (software renderer, CPU raster, a surface mid-resize) chrome uses `glass-chrome-noblur` (`#0e0f13b8` / `#ffffffd9`), still translucent; only Reduce transparency is opaque. | §5.3 opaque fallback | The opaque fallback made the sidebar, rail and settings rail slabs that ignored the backdrop. |
| **Settings joins the system**: same canvas and bleed, positioned to continue the library's backdrop (`VideoPicker.current-bleed`, `bleed-y`, `bleed-h`); each row group and each overview card is a glass card with the same lift as the library cards. | Settings' flat `picker-bg` slab | Settings looked like a different app. |
| **Renderer sentinel records the PID** (`RendererState.pending_pid`). A sentinel owned by a running process is a concurrent launch, not a crash, so it never demotes. After a crash and re-exec the PID is unchanged, so our own PID still counts as a crash. | §3.2 crash sentinel | Two quick launches demoted Skia → FemtoVG → software, and the UI fell back to opaque chrome. |

### 19.3 Icon color rule and Settings motion

**Design rule: one icon ramp.** Every icon on a theme-polarity surface uses the sidebar's ramp,
and nothing else:

| State | Token |
|---|---|
| Rest | `Theme.icon-muted` |
| Hovered, selected, active, pressed | `Theme.icon-primary` |
| Disabled / placeholder | `Theme.icon-disabled` |

- Icons never take the accent. State that needs emphasis is carried by the *surface* (raised
  GlassSurface, focus ring, toggle fill), not by tinting the glyph. `IconButton.accent` therefore
  only recolors in `media` mode (`media-accent` over video); in theme polarity the `active` fill
  shows the state.
- Over video, the `media-icon*` twins apply. Semantic status glyphs (`banner-warn-text`,
  `danger`) and the dashed SET chip stroke (`keycap-unset-stroke`) are the only exceptions.
- Icon color changes animate (`animate colorize { duration: Theme.motion-base }`) wherever the
  state can change under the pointer.
- Enforced by `scripts/lint-ui.py` rule 3 (an allowlist on every `colorize:` expression), run as
  the `lint_ui` ctest.

Applied: Settings overview cards (were accent), the combo-box check mark, popover menu items
(selected was accent; the rest now muted, primary on hover), the keycap SET chip, the shelf
"See all" chevron, and the Settings rail (now also brightens on hover).

**Settings motion.** All durations come from the motion tokens, so the one-frame appearance cut
(`Theme.switching`) zeroes them; raw `120ms` / `150ms` literals in Settings were replaced.

| Element | Motion |
|---|---|
| Opening Settings | Content column slides 12px → 0 (unchanged) and fades in. |
| Category change | The page cuts to transparent at `motion-rise` (8px) below rest, then eases in over `motion-view` (220ms, `cubic-bezier(0.2, 0, 0, 1)`). A 16ms single-shot `Timer` separates the cut from the ease. |
| Rail active state | One raised GlassSurface indicator glides between items (`motion-view`, same curve) instead of each item owning its own surface. On Overview, which has no rail item, it fades out in place. |
| Overview cards | Cascade in: each card fades and rises with `delay: index × motion-stagger` (28ms). The rise sits on a wrapper so it never fights the hover lift. The card text now lifts with the card on hover. |
| Toggle switch | The knob stretches 16 → 20px while pressed (`motion-press`), then slides. |
| Buttons | Press scale 0.97, same as the hero and rail pills. |

New tokens: `motion-stagger`, `motion-rise`, `settings-rail-item-height`.

### 19.4 Opening and closing Settings

Supersedes the "no opacity animation on the layer" rule of
[configuration-ui-spec.md §5.1](configuration-ui-spec.md) for this one layer. Settings is
translucent only during the transition. At opacity 1.0 no offscreen layer is created, so the
cost is limited to the length of the transition rather than every frame.

| t | Open | Close |
|---|---|---|
| 0 | Layer mounted at opacity 0, column 12px low | Content clears: rail items and the page fade out over `motion-view` (220ms) and the page sinks by `motion-rise`; the indicator fades over `motion-base`. Input already passes to the library |
| +16ms | Layer fades in over `motion-view` (220ms); column settles 12px → 0 | |
| +`motion-fast` (120ms) | Content arrives: rail items and indicator fade in, the page fades and rises (`content-in`) | Layer fades out over `motion-view`; column sinks 0 → 12px (`layer-held` in settings-view.slint) |
| +`motion-fast` + `motion-view` + 40ms | | Layer unmounted (`settings-mounted` in app-window.slint) |

- **Close is the exact inverse of open:** the same durations and the reverse order, with
  time-reversed easing: `ease-in` for `ease-out`, and `cubic-bezier(1, 0, 0.8, 1)` for
  `cubic-bezier(0.2, 0, 0, 1)`.
- **The layer stays mounted through the close:** `settings-mounted` is raised while Settings is
  open and lowered only by the unmount timer. Raising it from a `changed settings-open` handler
  doesn't work, because `changed` runs asynchronously: the `if` could see both flags false and
  destroy the layer before the close played. This was why closing showed no transition.

- **Why the sequencing:** the library and Settings share the canvas, the spatial bleed and the
  sidebar position, so the surfaces cross-fade as one. Their text does not. Without the
  sequencing, "Home" and "General" overlap mid-fade.
- **Entrances start one frame after creation:** a value set in `init` is already in place at
  the first evaluation, so Slint never animates it. This was why the original 12px open slide
  never played.
- **Category changes don't touch the rail items:** they only replay the page transition and
  the overview card cascade.

### 19.5 Popover pop-in and pop-out

Every floating menu moves the same way. That covers the 7 player and header popovers (Open,
Open URL, Subtitles, Audio, Chapters, quick Settings, App Menu), the picker context menu, the
Settings dropdown and the breadcrumb overflow menu. The motion lives in one component,
`PopoverSurface` (`ui/components/popover-surface.slint`), which wraps `GlassSurface`.

| | In | Out |
|---|---|---|
| Start | One frame after creation | When `open` goes false |
| Opacity | 0 → 1 over `motion-base` (160ms), ease-out | → 0 over `motion-fast` (120ms), ease-in |
| Scale | 0.94 → 1, `cubic-bezier(0.34, 1.3, 0.64, 1)` (slight overshoot) | → 0.97, ease-in |
| Drift | 8px toward the trigger → 0, same curve as the scale | → 4px toward the trigger, ease-in |
| Unmount | | After `motion-fast` + 40ms |

- **It grows out of its trigger:** the scale origin sits on the edge facing the trigger, at the
  trigger's x. Header menus unfold downward, control-bar popovers unfold upward from their
  button, a context menu unfolds from the click point, and the Open URL modal rises from
  slightly below centre.
- **A closing popover swallows clicks** instead of acting on them, and input already passes to
  whatever opens next.
- **Staying mounted for the exit:** each owner keeps a "held" flag. It is raised while the
  popover is open and lowered only by a timer once the exit has played (`held` in
  `popovers.slint`, `context-menu-held` in `video-picker.slint`). It is never raised in
  reaction to the close, because `changed` runs asynchronously (§19.4). Switching popovers
  (for example Open → Open URL) plays the old one's exit while the new one enters, and
  reopening a popover mid-exit reverses the same surface.
- **PopupWindow menus** (Settings dropdown, breadcrumb overflow): Slint destroys a
  `PopupWindow` the moment it auto-closes, so these use `close-policy: no-auto-close`, cover the
  window, and hold a `MenuSheet` (`ui/components/menu-sheet.slint`). The sheet places the card
  under the trigger, or above it when there is no room below, and closes on an outside click,
  the wheel or Esc. It plays the exit and then calls `popup.close()`. The window size comes
  from `Theme.window-width` / `Theme.window-height`, which `MainWindow` keeps current.
- **Blur stays on during the transition.** Scale is a transform, not a resize of the blurred
  surface (§5.2.2). During a switch, two blurred popovers are on screen for at most
  `motion-fast`.
