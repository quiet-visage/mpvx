# Android Port & Compile-Time Platform Architecture — Technical Specification

> **Document Status:** `IN PROGRESS`: Phase 1 complete on 2026-12-06 (§14.1); Phase 2 implemented, device verification pending (§14.3); remaining work in §14.2. (Authored 2026-12-05 after a codebase audit of build, renderer, platform seams and cloud layer.)  
> **Related Specs:** [Configuration UI Spec](configuration-ui-spec.md) · [Glass Visual Language UI Spec](glass-visual-language-ui-spec.md) · [Mini Player UI Spec](mini-player-ui-spec.md) · [Main Media Controls UI Spec](main-media-controls-ui-spec.md) · [Video Picker UI Spec](video-picker-ui-spec.md) · [Google Drive Spec](https://github.com/quiet-visage/mpvx-plugin-gdrive/blob/main/docs/google-drive-spec.md) · [Watch History & Resume Spec](watch-history-resume-spec.md) · [Playlists & Watch Queue Spec](playlists-queue-spec.md)  
> **Target Toolchain & Dependencies:** Desktop unchanged (GCC 16 `-freflection`, Slint `1.19.0`, `libmpv` 2.5). Android: NDK r30 (exact pin in `android/toolchain.env`) with the **clang-p2996** reflection fork and its libc++ as the compiler (commit pinned in `android/toolchain.env`, §4.1), `arm64-v8a`, minSdk 29, Slint built from source with the Android backend and Skia-GL (Rust stable builds Slint's `libslint_cpp.so`; there is no mpvx Rust code), prebuilt `libmpv` from pinned mpv-android buildscripts.

> **Since 2026-12-28, Google Drive isn't a part of mpvx.** `src/cloud/` is gone: its generic parts are in `src/plugin/` and `sdk/cpp/`, the rest in the repository [mpvx-plugin-gdrive](https://github.com/quiet-visage/mpvx-plugin-gdrive) ([Plugin System Spec §13](plugin-system-spec.md)). How Android gets it, where plugins can't be installed, is open.

This specification covers (a) every concern raised in porting **mpvx** to Android — compilation, storage, video/efficiency, UI, cloud, lifecycle, debugging, testing, adb workflow — and (b) a **compile-time platform architecture** in which desktop and Android code meet only through interfaces selected at build time, so that no Android code ships in the desktop binary and no desktop-session code ships in the APK, while the portable share of the codebase is maximised.

Statements marked **[verify Sx]** depend on third-party behaviour that must be confirmed by the named spike (§15) before the dependent work starts.

---

## 1. Goals, Non-Goals & Design Decisions

### 1.1 Goals
1. **One codebase, two products, zero leakage.** Platform-specific code is selected by CMake per target. The desktop binary contains no JNI, `ANativeWindow`, SAF or Keystore code; the Android `.so` contains no D-Bus, XDG portal, `xdg-open`, zenity/kdialog, Secret Service or yt-dlp code. Leakage is caught mechanically (§3.7), not by review.
2. **Maximise portable code.** Player, renderer, library, watch history, queue, playlists, config, keymap, media metadata, Drive client and every app controller stay single-source. The target is ≥ 85 % of non-UI C++ lines and ≥ 80 % of `.slint` lines shared (§3.8).
3. **Interfaces are resolved at compile/link time.** No virtual dispatch or runtime `if (android)` checks are needed for platform selection; conformance is enforced by `static_assert` on concepts and by shared contract tests.
4. **Efficient playback on phones.** Hardware decode with no CPU round-trip of decoded frames on the default path; idle UI draws zero frames during plain playback where the architecture allows (§5.3, §9).
5. **The Taskfile is the single source of truth** for building, packaging, installing, running, debugging, testing and profiling — on desktop and on device. Docs, scripts and agents invoke `task …`, never raw `adb`/`gradle`/`cmake` sequences (§13).
6. **The desktop product does not regress.** Every refactor in Phase 0 lands on desktop first, behind the existing test suite, before any Android code exists.

### 1.2 Non-Goals
- iOS, Windows or macOS ports (the architecture must not preclude them, but no work is planned).
- Android TV / D-pad-first UI in the first release (kept possible; see §8.7).
- armeabi-v7a and x86 (32-bit) ABIs.
- Feature parity for yt-dlp-backed features on Android in the first release (§7.4).
- Replacing Slint with native Android Views/Compose.

### 1.3 Design Decisions

| # | Question | Decision | Where |
| :--- | :--- | :--- | :--- |
| 1 | How are platform backends selected? | **Link-time selection.** Each port is one header declaring a concrete `final` type; exactly one `.cpp` per platform defines it; CMake compiles only `src/platform/${MPVX_PLATFORM}/`. Conformance via concepts + `static_assert`. | §3.3 |
| 2 | How does platform code reach portable code? | **Composition root per platform.** `main()` (Linux) / `mpvx_android_main()` (Android) build the ports and call portable `mpvx::app::run(AppPorts&)`; portable services keep receiving `std::function` hooks as today (`.open_url`, `.post`, `.default_library_root`). | §3.5 |
| 3 | How are platform-only features gated? | **Compile-time capability constants** (`mpvx::platform::caps`) generated by CMake, plus source selection. Config fields carry a `cfg::platforms{…}` annotation so Settings and the file codec skip fields a platform lacks. | §3.4 |
| 4 | How do platform-specific UI pieces work in Slint? | **`@platform` Slint library path** resolved by CMake to `ui/platform/desktop/` or `ui/platform/android/`; both directories export the same component names. Runtime `touch-mode` only for layout density. | §3.6 |
| 5 | What compiles mpvx for Android given the GCC 16 reflection requirement? | **Clang: option A (clang-p2996 fork + its libc++) is favoured.** Its benefits (NDK-native compiler, HWASan/sanitizers, first-class tooling) outweigh the risks of an unmaintained GCC Android target (C) and the refactor and dual-backend cost of host codegen (B). Spike S1 validates A; C and B remain contingencies only if S1 shows A is unworkable. | §4.1 |
| 6 | How does Slint (Rust-only Android support) host a C++ app? | **Slint's own `libslint_cpp.so`** (built with the Android backend) owns `android_main`, initialises the backend and calls the C++ `slint_main()` defined in `libmpvx.so`. No mpvx Rust shim. Confirmed by S2 (§4.2). | §4.2 |
| 7 | Default video path on Android? | **mpv OpenGL render API into Slint's GLES context** with `hwdec=mediacodec` via AImageReader interop (confirmed by S3, §15.1); software path stays as last-resort tier. SurfaceView/HWC overlay path is a Phase 4 optimisation. | §5.3 |
| 8 | Is the GL render path Android-only? | **No — it is portable** and lands on desktop first (Phase 0), replacing the CPU copy path where a GL context exists. | §5.3 |
| 9 | Where does Java/Kotlin code live? | **One small Kotlin layer** (`MpvxActivity extends NativeActivity` + services) for SAF, intents, MediaSession, PiP, insets, Back, foreground service. Everything else stays native. | §5.1 |
| 10 | How is logging carried to logcat? | Phase 1: stdout/stderr pipe → logcat thread in the Android backend (no portable changes). Later: portable `mpvx::log` facade with per-platform sink. | §5.5 |
| 11 | How are raw device commands prevented? | All commands live in `taskfiles/android.yml`; Claude Code permissions allow `task …` and deny raw `adb`/`fastboot`/`gradlew`; destructive tasks use Task `prompt:`. | §13 |

### 1.4 Open Decisions (owner: maintainer)

| # | Question | Options | Recommendation |
| :--- | :--- | :--- | :--- |
| O1 | Distribution channel | Play Store · sideload/F-Droid-style | Design for Play constraints (no `MANAGE_EXTERNAL_STORAGE`, 16 KB pages, current target-API requirement); sideload is then free. |
| O2 | Form factors in v1 | Phone · phone + tablet · + Android TV | Phone + tablet (same layouts, breakpoints). TV later. |
| O3 | Application ID | — | TBD; Taskfile reads it from `android/toolchain.env` (`APP_ID`). |
| O4 | Reflection toolchain | A · C · B | **Resolved (2026-12-05): A, Clang (clang-p2996), favoured** (§4.1). **S1 passed (2026-12-06)**, see §15.1. |
| O5 | Google sign-in model | Desktop OAuth client + loopback · Android client + native Authorization API | Native Authorization API (§7.2). |

---

## 2. Concern Traceability Matrix

| ID | Area | Concern | Current location | Addressed in |
| :--- | :--- | :--- | :--- | :--- |
| **C1** | Build | Build hard-fails without GCC 16 `-freflection`; NDK ships Clang only | `CMakeLists.txt:29-40` | §4.1 |
| **C2** | Build | Reflection is pervasive: `[[=cfg::…]]` annotations in `config.hpp`, `template for` in `config.cpp`, `config_bridge.cpp`, `settings_controller.cpp`, `main.cpp`, `keymap.hpp` | `include/mpvx/reflect.hpp`, `src/schema.hpp` | §4.1 |
| **C3** | Build | Other C++26 library features (`std::print`, `std::jthread`/`stop_token`, `std::expected`, …) may be missing from the Android C++ runtime | whole tree | §4.1 (S1 audit) |
| **C4** | Build | Slint is fetched as a Linux-only prebuilt; Android support is Rust-only | `cmake/Dependencies.cmake:66-100` | §4.2 |
| **C5** | Build | `slint-compiler` must run on the host while cross-compiling | `slint_target_sources` | §4.2 |
| **C6** | Build | libmpv/ffmpeg/libass/curl/OpenSSL need Android builds | `scripts/setup-deps.sh` | §4.3 |
| **C7** | Build | 16 KB page-size alignment required for current Play submissions | — | §4.5 |
| **C8** | Build | Parallel builds previously OOM'd the build machine; Rust/Gradle add their own parallelism | `Taskfile.yml` `JOBS` | §4.6 |
| **C9** | Runtime | Backend hard-coded to `winit`; renderer re-exec crash guard cannot work on Android | `src/app/renderer_policy.cpp:190-215` | §5.3.4 |
| **C10** | Video | Software render path (`MPV_RENDER_API_TYPE_SW`, `rgb0`, per-pixel alpha loop, per-frame texture upload) is too costly on phones | `src/renderer.cpp:43-48, 196-260` | §5.3 |
| **C11** | Video | `av_jni_set_java_vm` must be called before mpv init or MediaCodec silently fails | — | §5.3.2 |
| **C12** | Runtime | EGL surface is destroyed on background; mpv GL context must follow | — | §5.2 |
| **C13** | Runtime | Process death without destructors loses unsaved state | `src/watch_history.cpp` flush policy | §5.2 |
| **C14** | Runtime | stdout/stderr go to `/dev/null` on Android; all `std::println` logging is lost | whole tree | §5.5 |
| **C15** | Runtime | Env-var switches (`MPVX_CLOUD_DEBUG`, `SLINT_BACKEND`) cannot be set for apps | `src/cloud/http.cpp:275`, `renderer_policy.cpp:190` | §5.6 |
| **C16** | Storage | XDG path resolvers live in the portable `library.hpp` | `include/mpvx/library.hpp:285-294` | §3.3, §6.1 |
| **C17** | Storage | File picker is portal/zenity/kdialog via sd-bus + `posix_spawn` | `src/file_dialog.cpp` | §6.3 |
| **C18** | Storage | `xdg-open` spawned from portable library code (2 sites) and cloud service | `src/library.cpp:2747, 3102`, `src/cloud/service.cpp:109-144` | §3.3 |
| **C19** | Storage | Scoped storage: paths vs `content://` URIs; mpv cannot open `content://` | `src/local_source.cpp` | §6.2 |
| **C20** | Storage | Watch history / playlists keyed by path; SAF items have no stable path | `src/watch_history.cpp`, `src/playlists.cpp` | §6.4 |
| **C21** | Cloud | Secret Service over D-Bus; file fallback location is XDG | `src/cloud/secret_store.*` | §7.3 |
| **C22** | Cloud | OAuth loopback flow while the app is backgrounded; Google client-type policy | `src/cloud/oauth.cpp:199` | §7.2 |
| **C23** | Cloud | No system CA bundle path for libcurl | `src/cloud/http.cpp` | §7.1 |
| **C24** | Cloud | yt-dlp subprocess (Python) unavailable | `src/cloud/ytdlp.cpp`, `transfer_queue.cpp:523-541` | §7.4 |
| **C25** | Cloud | Background transfers die with the activity | `src/cloud/transfer_queue.cpp` | §7.5 |
| **C26** | UI | ~12.4k lines of desktop Slint: hover-revealed controls, keyboard chords, keycaps, popovers, small hit targets | `ui/**` | §8 |
| **C27** | UI | Safe-area insets, soft keyboard, Back button, density | — | §8.3–8.5 |
| **C28** | UI | Mini player maps to Android PiP rather than an in-window overlay | `ui/components/mini-*.slint` | §8.6 |
| **C29** | UI | Translucent glass layers and shadows cost fill-rate on mobile GPUs | `ui/theme.slint`, `glass-surface.slint` | §8.8, §9 |
| **C30** | Power | High-refresh displays, thermal throttling, cache sizes, wake locks | — | §9 |
| **C31** | Security | Auto Backup would upload `cloud-secrets.json`; exported components; debuggable builds | — | §10 |
| **C32** | Test | `MPVX_TEST_DATA_DIR` is an absolute host path compiled into tests | `tests/CMakeLists.txt` | §11.2 |
| **C33** | Test | Linux-specific tests (`test_file_dialog.cpp`, D-Bus secret tests) mixed with portable tests | `tests/` | §11.1 |
| **C34** | Tooling | Device commands scattered/ad hoc; risk of destructive or wrong-device commands | — | §13 |
| **C35** | Arch | `main.cpp` (2,576 lines) mixes portable wiring with Linux specifics | `src/main.cpp` | §3.5 |

---

## 3. Compile-Time Platform Architecture

### 3.1 Layers and the Dependency Rule

```
┌──────────────────────────────────────────────────────────────────────┐
│ Entry / composition root (per platform)                              │
│   linux:   src/platform/linux/main.cpp      → app::run(ports)        │
│   android: libslint_cpp.so android_main → slint_main() (entry.cpp)  │
│                                              → app::run(ports)       │
├──────────────────────────────────────────────────────────────────────┤
│ Portable app layer   src/app/**  ui/** (minus ui/platform/*)         │
│   controllers, app::run wiring, Slint-generated MainWindow           │
├──────────────────────────────────────────────────────────────────────┤
│ Portable services    src/*.cpp  src/cloud/* (minus platform files)   │
│   player, renderers, library, watch history, queue, playlists,       │
│   config, keymap, media_meta, Drive API/index/stream/transfers       │
├──────────────────────────────────────────────────────────────────────┤
│ Port contracts       include/mpvx/platform/*.hpp  (portable headers) │
├───────────────────────────────┬──────────────────────────────────────┤
│ src/platform/linux/**         │ src/platform/android/**              │
│ XDG, portal, zenity, sd-bus,  │ JNI bridge, SAF, Context dirs,       │
│ Secret Service, xdg-open,     │ Keystore, logcat, ANativeWindow,     │
│ yt-dlp spawn, winit select    │ thermal, MediaSession glue           │
├───────────────────────────────┴──────────────────────────────────────┤
│ OS: POSIX/glibc + desktop session │ POSIX/bionic + Android framework │
└──────────────────────────────────────────────────────────────────────┘
```

**Dependency rule.** Arrows point down only. Portable layers may include `include/mpvx/platform/*.hpp` but never anything under `src/platform/`, never `<jni.h>`, `<android/*>`, `<systemd/*>`, `<spawn.h>`, and never call `getenv("XDG_*")`. Plain POSIX available in both glibc and bionic (minSdk 29: `open`, `flock`, `getrandom`, `statvfs`, `poll`, `pipe2`) is **portable** — the dividing line is *desktop-session services vs Android-framework services*, not *Linux vs Android kernel*.

### 3.2 Directory Layout

```
include/mpvx/                 portable public API (unchanged)
include/mpvx/platform/        port contracts (portable headers, §3.3)
  paths.hpp  file_picker.hpp  url_opener.hpp  secrets.hpp  log_sink.hpp
  power.hpp  content.hpp  media_session.hpp  net_status.hpp  caps.hpp.in
src/                          portable services (as today, minus moved code)
src/app/                      portable controllers + app_run.cpp (from main.cpp)
src/cloud/                    portable cloud (http, oauth core, drive_*, transfer_queue)
src/platform/linux/           main.cpp, paths_xdg.cpp, file_picker_portal.cpp,
                              url_opener_xdg.cpp, secrets_dbus.cpp, ytdlp_spawn.cpp,
                              backend_winit.cpp
src/platform/android/         entry.cpp (mpvx_android_main), jni_bridge.*,
                              paths_context.cpp, file_picker_saf.cpp,
                              url_opener_intent.cpp, secrets_keystore.cpp,
                              log_logcat.cpp, power_android.cpp, content_fd.cpp,
                              saf_tree_source.cpp
src/platform/common/          POSIX helpers both backends may use (optional)
ui/                           portable Slint
ui/platform/desktop/          @platform components for desktop
ui/platform/android/          @platform components for Android (same exported names)
android/                      Gradle project, AndroidManifest.xml, Kotlin layer
  local.env                   per-machine settings (ADB_BIN), gitignored
  toolchain.env               pinned NDK/SDK/Rust/JDK/mpv-android versions, APP_ID
tools/schema-gen/             only if option B is chosen (§4.1)
taskfiles/android.yml         device + Android build tasks (included by Taskfile.yml)
tests/                        portable tests
tests/platform/contract/      port contract tests, compiled against the active backend
tests/platform/linux/         e.g. test_file_dialog.cpp (zenity argv, portal path)
tests/platform/android/       JNI-free Android backend tests runnable via adb shell
```

### 3.3 Port Contracts (Link-Time Polymorphism)

Each port is **one header, one concept, one concrete type, one definition per platform.**

```cpp
// include/mpvx/platform/paths.hpp  — portable
namespace mpvx::platform {

struct AppDirs {
    std::filesystem::path config;   // linux: $XDG_CONFIG_HOME/mpvx  android: Context.getFilesDir()/config
    std::filesystem::path state;    // linux: $XDG_STATE_HOME/mpvx   android: getFilesDir()/state
    std::filesystem::path data;     // linux: $XDG_DATA_HOME/mpvx    android: getFilesDir()/data
    std::filesystem::path cache;    // linux: $XDG_CACHE_HOME/mpvx   android: getCacheDir()
    std::filesystem::path bulk;     // large staged files. linux: cache  android: getExternalFilesDir()
    std::filesystem::path user_import; // adb-writable drop dir. linux: config  android: getExternalFilesDir()/import
    std::vector<std::string> default_library_roots; // linux: XDG videos  android: MediaStore video volume(s)
};

template <class T>
concept PathsPort = requires(const T& t) {
    { t.dirs() } -> std::same_as<const AppDirs&>;
};

class Paths final {              // defined in exactly one src/platform/<p>/paths_*.cpp
public:
    [[nodiscard]] const AppDirs& dirs() const noexcept;
    // platform-private state behind a pimpl when needed
};

} // namespace mpvx::platform
```

Every backend TU ends with `static_assert(mpvx::platform::PathsPort<mpvx::platform::Paths>);`. Because the class is declared once, a backend that forgets a member fails to compile; a backend that is absent fails to link. No vtables, no runtime checks.

**Initial port set** (each replaces a seam found in the audit):

| Port | Replaces | Linux backend | Android backend |
| :--- | :--- | :--- | :--- |
| `Paths` | `resolve_xdg_*` in `library.hpp` (C16) | XDG resolvers (moved from `library.cpp`) | dirs passed in from Kotlin at startup |
| `FilePicker` | `run_file_dialog_blocking` (C17) | portal → zenity → kdialog (moved `file_dialog.cpp`) | SAF `ACTION_OPEN_DOCUMENT(_TREE)` via JNI |
| `UrlOpener` | `xdg-open` spawns, `cloud::open_external` (C18) | portal OpenURI → `xdg-open` | `Intent.ACTION_VIEW` / Custom Tab |
| `SecretStore` (exists as virtual base) | `DbusSecretStore`/`FileSecretStore` (C21) | Secret Service, file fallback | file store in app-private dir, wrapped with Android Keystore AES-GCM key |
| `LogSink` | raw `std::println` (C14) | stderr | `__android_log_write` |
| `Power` | — (C30) | no-op / screensaver inhibit (future) | `FLAG_KEEP_SCREEN_ON`, `AThermal_*`, `ANativeWindow_setFrameRate` |
| `ContentResolver` | — (C19) | identity (paths) | `content://` → `fd` via `ContentResolver.openFileDescriptor` |
| `MediaSession` | — | no-op (MPRIS later) | MediaSession + foreground service via Kotlin |
| `NetStatus` | — | always unmetered | `ConnectivityManager` metered/online |

Ports that exist on one platform only (e.g. `YtdlpRunner`) are **not ports** — they are desktop-only modules gated by capability (§3.4).

`SecretStore` keeps its existing virtual interface because tests already inject fakes through it and because the Linux backend chooses between two implementations at runtime (keyring available or not). That is acceptable: link-time selection decides *which implementations exist in the binary*; runtime choice among them is fine.

### 3.4 Capability Constants and Platform-Aware Config

CMake generates `include/mpvx/platform/caps.hpp` from `caps.hpp.in`:

```cpp
namespace mpvx::platform::caps {
inline constexpr bool desktop       = @MPVX_CAP_DESKTOP@;
inline constexpr bool android       = @MPVX_CAP_ANDROID@;
inline constexpr bool ytdlp         = @MPVX_CAP_YTDLP@;        // linux only
inline constexpr bool keyboard_ui   = @MPVX_CAP_KEYBOARD_UI@;  // keybinds editor, keycaps
inline constexpr bool external_mini = @MPVX_CAP_IN_WINDOW_MINI@; // desktop mini overlay vs Android PiP
inline constexpr bool gl_video      = @MPVX_CAP_GL_VIDEO@;
}
```

Rules:
1. **Source selection first.** If a feature has its own `.cpp` (e.g. `ytdlp_spawn.cpp`), CMake simply does not compile it on Android; portable code reaches it only through a `std::function` hook wired by the composition root, which is empty on Android.
2. **`if constexpr (caps::x)` second**, for small inline branches in portable code. A function named only inside a discarded `if constexpr` statement need not be defined ([basic.def.odr]), so desktop-only functions can be *declared* in a portable header and *defined* only in the Linux backend.
3. **Never `#ifdef __ANDROID__` in portable code.** `#if` is allowed only inside `src/platform/<p>/` and in `caps.hpp.in`.
4. **Config fields declare their platforms.** New annotation `cfg::platforms{desktop | android}` (default: both). The reflection field walk (and codegen, if B) skips fields not available on the active platform: they are neither shown in Settings nor written to `config.toml`; if present in a file they are preserved verbatim (round-trip safe) but ignored. Initial desktop-only fields: yt-dlp path, renderer choice override, keybinds section, any portal/XDG options. Android-only fields: background playback, PiP auto-enter, metered-network sync policy.
5. **Platform defaults** come from `platform::defaults()` consulted by schema default initialisers (e.g. `hwdec` default `mediacodec` on Android, smaller demuxer cache, §9).

### 3.5 Composition Root Split (`main.cpp` → `app::run`)

`src/main.cpp` (2,576 lines) is today's composition root. It is split into:

- `src/app/app_run.cpp` — **portable**. `int mpvx::app::run(AppPorts& ports, const AppArgs& args)`: builds `ConfigStore`, `Player`, renderer, `Library`, controllers, binds every UI callback, owns all `slint::invoke_from_event_loop` glue, runs the event loop. Everything in `main.cpp` that does not name an OS facility moves here.
- `src/platform/linux/main.cpp` — `main(argc, argv)`: parse CLI, select Slint backend/renderer (`renderer_policy`), construct Linux ports, call `app::run`.
- `src/platform/android/entry.cpp` — `extern "C" int mpvx_android_main(const MpvxAndroidInit*)`: attach JNI, call `av_jni_set_java_vm`, install logcat sink, construct Android ports from the dirs/SDK level passed in, call `app::run`.

```cpp
struct AppPorts {
    platform::Paths&          paths;
    platform::FilePicker&     picker;
    platform::UrlOpener&      urls;
    platform::Power&          power;
    platform::ContentResolver& content;
    platform::MediaSession&   media_session;
    platform::NetStatus&      net;
    std::shared_ptr<cloud::SecretStore> secrets;   // virtual, see §3.3
    // desktop-only hooks: empty std::function on Android
    std::function<cloud::YtdlpConfig()> ytdlp;
};
```

This is the largest single reuse lever: after the split, the Android entry should be a few hundred lines.

### 3.6 Platform-Specific UI in Slint

Slint has no conditional compilation, so platform variance is expressed at **import resolution time**:

- CMake passes `LIBRARY_PATHS platform=${CMAKE_SOURCE_DIR}/ui/platform/${MPVX_UI_PLATFORM}` to `slint_target_sources` for both the app and the test target.
- Portable files import platform pieces as `import { PlayerGestures, KeybindsPage, MiniSurface } from "@platform/index.slint";`.
- `ui/platform/desktop/index.slint` and `ui/platform/android/index.slint` export **identical component names and property/callback signatures**. A missing or mismatched export is a Slint compile error — this is the UI's interface check.
- `slint-project.json` gains the desktop library path so the LSP/viewer resolve `@platform` (verify the project file supports library paths; otherwise document `SLINT_LIBRARY_PATH` for the LSP).
- Examples: `KeybindsPage` (desktop: full editor; Android: empty stub or Bluetooth-keyboard hint), `PlayerGestures` (desktop: pass-through; Android: swipe/double-tap/pinch layer), `MiniSurface` (desktop: corner overlay; Android: PiP placeholder).
- Runtime differences that are *density* rather than *capability* (hit-target size, spacing, breakpoints) use a portable global `Theme.touch-mode` set once from C++ at startup, not separate components.

### 3.7 Leakage Enforcement

| Layer | Mechanism | Task |
| :--- | :--- | :--- |
| Source | `scripts/lint-platform.py`: fails if portable dirs (`include/mpvx/`, `src/` excl. `src/platform/`, `src/app/`, `ui/` excl. `ui/platform/`) contain banned includes/tokens (`<jni.h>`, `<android/`, `sd_bus`, `<systemd/`, `<spawn.h>`, `posix_spawn`, `xdg-open`, `zenity`, `kdialog`, `XDG_`, `__ANDROID__`), or if `src/platform/linux` names Android APIs and vice versa. | `task check:platform` |
| Header | Every header under `src/platform/android/` starts with `#if !defined(__ANDROID__)` / `#error`; Linux backend headers with the inverse. | compile |
| Build | `src/platform/<other>/` is never added by CMake; no globbing across platform dirs. | compile |
| Binary | `task check:symbols`: `nm -D`/`readelf --dyn-syms`/`strings` on the desktop binary must contain no `Java_`, `ANativeWindow_`, `AAudio`, `__android_log`; the Android `.so` must contain no `sd_bus_`, `xdg-open`, `zenity`, `org.freedesktop`. | `task check:symbols` |
| Contract | `tests/platform/contract/*` compiled against the active backend on each platform (§11.1). | `task test`, `task android:test` |

`task check` runs lint, format check, desktop build + tests, and — when the Android toolchain is present — the Android build and symbol checks.

### 3.8 Reuse Inventory (Audit Snapshot)

| File(s) | Status | Work |
| :--- | :--- | :--- |
| `player.cpp`, `queue.cpp`, `playlists.cpp`, `keymap.cpp`, `media_meta.cpp`, `toml_subset.cpp`, `cloud_uri.cpp` | Portable | mpv option defaults via `platform::defaults()` |
| `renderer.cpp` (SW) | Portable | keep as last tier; add portable GL renderer (§5.3) |
| `library.cpp` | Portable after edits | move `resolve_xdg_*` → `Paths`; 2× `xdg-open` → `UrlOpener` |
| `watch_history.cpp`, `fs_util.cpp`, `local_source.cpp` | Portable (POSIX on bionic, minSdk ≥ 28 for `getrandom`) | identity keys for content URIs (§6.4) |
| `config.cpp`, `reflect.hpp`, `schema.hpp` | Portable under A (favoured) or C; needs facade only if the B contingency is taken | `cfg::platforms` annotation |
| `file_dialog.cpp` | Linux-only | → `src/platform/linux/`; filter helpers stay portable |
| `src/app/*` | Portable | `renderer_policy.cpp` split: tier/demotion logic portable, backend selection per platform |
| `main.cpp` | Mixed | split per §3.5 |
| `cloud/http, json, drive_*, token_provider, accounts, links, transfer_queue` | Portable | CA bundle config (§7.1); `statvfs`/`flock` fine on bionic |
| `cloud/oauth.cpp` | Portable core (PKCE, token exchange) | flow front-end per platform (§7.2) |
| `cloud/secret_store.cpp` | Split | `FileSecretStore` portable; `DbusSecretStore` → Linux backend |
| `cloud/service.cpp` | Mostly portable | `spawn_detached`/portal OpenURI → `UrlOpener` |
| `cloud/ytdlp.cpp` | Desktop-only | parsing (`parse_info_json`, `plan_transfer`) portable; process spawning → Linux backend |
| `ui/**` | ~80 % portable target | platform components via `@platform` (§3.6) |

---

## 4. Toolchain & Compilation

### 4.1 The Reflection Compiler Problem (C1–C3)

mpvx requires P2996/P3394/P1306 (reflection, annotations, expansion statements) and uses them in headers (`[[=cfg::label("…")]]` in `config.hpp`) as well as in sources. A compiler without these features cannot even parse `config.hpp`. Three candidates:

| Option | Description | Pros | Cons / risks |
| :--- | :--- | :--- | :--- |
| **A. clang-p2996** (favoured) | Bloomberg's reflection fork of Clang, targeting `aarch64-linux-android` with the NDK sysroot, plus libc++ (with `<meta>`) built from the same fork for bionic. | Clang is the NDK's native compiler; sanitizers/HWASan/simpleperf symbolisation "just work". | Fork churn; semantic differences from GCC 16 (`reflect.hpp` already documents a GCC-specific `const T` quirk) mean two dialects to keep compiling; building libc++ for bionic is non-trivial. |
| **C. GCC 16 cross** | GCC 16 configured `--target=aarch64-linux-android` against the NDK sysroot, linking libstdc++ statically into `libmpvx.so`. | Same compiler and reflection semantics as desktop. All external dependencies (libmpv, curl, OpenSSL, Slint's FFI) are C ABIs, so a private static libstdc++ alongside `libc++_shared` in the process is safe if no C++ types cross library boundaries. | Android target in GCC is unmaintained since NDK r18; libstdc++ may need bionic patches; no HWASan; tooling (ndk-stack, simpleperf) still works on the ELF. |
| **B. Host codegen** | A host tool (built with GCC 16) walks the reflected schema and emits plain C++ tables (enum names, field descriptors, visitors). An `MPVX_ANNOT(...)` macro expands to `[[=...]]` under reflection, to nothing otherwise. Reflection consumers go through a `mpvx::schema` facade with two implementations. | Works with stock NDK Clang forever. | Largest refactor; two implementations of the facade; risk that the desktop design gets constrained by the codegen backend. |

**Decision: Clang (option A) is favoured.** Weighing the table above, the benefits of A outweigh its risks, and they outweigh the risks of the alternatives:

- **Why A:** Clang is the NDK's native compiler, so the Android build stays on the supported path: HWASan and the other sanitizers, `ndk-stack`, simpleperf/Perfetto symbolisation and NDK CMake integration all work without workarounds, and the APK ships one C++ runtime (libc++) instead of a private static libstdc++ next to `libc++_shared`.
- **Why not C:** GCC's Android target has been unmaintained since NDK r18. Relying on it means owning bionic patches to libstdc++, losing HWASan, and debugging a toolchain nobody else ships for Android.
- **Why not B:** host codegen is the largest refactor, needs two implementations of the `mpvx::schema` facade, and risks bending the desktop reflection design around what the codegen backend can express.
- **Accepted risks of A, and how they are contained:** fork churn is contained by pinning the clang-p2996 commit in `android/toolchain.env` (`REFLECT_TOOLCHAIN`) and moving it only deliberately; GCC/Clang dialect drift (e.g. the GCC-specific `const T` quirk in `reflect.hpp`) is contained by `task check` building both compilers on every change; building libc++ for bionic is a one-off cost, done and cached by `android:setup`.

**Spike S1** (desktop only, no device) now *validates* A instead of choosing between A and C: compile `mpvx_core` + `config.cpp` + `config_bridge.cpp` + `tests/test_reflect.cpp` + `tests/test_config.cpp` with clang-p2996 and its libc++ for host `x86_64-linux-gnu`, then repeat the compile for `aarch64-linux-android` against the NDK sysroot. Pass criteria: compiles unmodified or with < 50 lines of portable changes; `test_reflect`/`test_config` pass on host. The same S1 run audits C3: every other C++26 library facility the tree uses must be available in the fork's libc++.

**S1 outcome (2026-12-06): A passes.** clang-p2996 at `562409c7` builds the whole tree, host and `aarch64-linux-android29`, with `-freflection-latest -fconstexpr-steps=67108864` (the default step limit is too low for the config schema walk). Portable changes:

- `include/mpvx/compat.hpp` (new, 124 lines): `compat::inplace_vector` and `compat::function_ref`. They alias `std::` when `__cpp_lib_inplace_vector` / `__cpp_lib_function_ref` are defined (GCC 16), otherwise minimal stand-ins, because the fork's libc++ ships neither. The stand-ins are the only part over the 50-line budget, and they go away once libc++ ships both facilities.
- About 20 lines at call sites: `keymap.hpp`, `watch_history.hpp/.cpp` and `library_source.hpp` use the `compat::` types; `keybinds_controller.cpp` and `config.cpp` call `erase(...)` through ADL instead of `std::erase`; `schema.hpp` renames its local `members_of` to `data_members_of`, which was ambiguous with `std::meta::members_of` through ADL under Clang.
- One test change: `test_keymap.cpp` unwraps a `std::expected` before comparing, because libc++'s `expected==` recursed on that type.

Android runtime: a static libc++/libc++abi built from the fork, in ABI namespace `__p2996`, linked into `libmpvx.so` with hidden symbols. libmpv and Slint keep using the NDK's `libc++_shared.so` in the same process. The Android runtimes are configured with `LIBCXX_HAS_{PTHREAD,RT,ATOMIC}_LIB=OFF`: bionic has no separate libpthread/librt, and the detected values end up as `dependent library` link directives.

Contingency: only if A fails S1, evaluate C and then B against the same criteria. Whatever ships, **the desktop build remains GCC 16** and the Android preset pins the Android compiler in `android/toolchain.env`.

### 4.2 Slint on Android (C4, C5)

- Slint's Android backend (`android-activity`) is exposed through the **Rust** `slint` crate. The C++ API is a thin header layer over the `slint-cpp` Rust crate's FFI.
- *Original plan, superseded by the S2 outcome below:* `android/shim/` is a Rust `cdylib` (`libmpvx.so`) that depends on `slint` (feature for the Android backend) **and** `slint-cpp` at the same version, so Cargo unifies them onto one `i-slint-core`. `android_main(app)` calls `slint::android::init(app)`, collects init data, then calls `extern "C" mpvx_android_main(...)` from the C++ static library `libmpvx_app.a` built by CMake. The C++ side uses the normal Slint C++ API, which now talks to the Android platform. **[verify S2]**
- Fallback if S2 fails: C++ implements `slint::platform::Platform` with `SoftwareRenderer` drawing into `ANativeWindow_lock` (supported C++ API, but CPU-rendered UI — acceptable only as a stopgap).
- `slint-compiler` (`.slint` → C++) is built or downloaded for the **host** and passed via `SLINT_COMPILER`; generated C++ is compiled by the Android toolchain.
- Renderer on Android must be OpenGL ES (FemtoVG or Skia-GL), not Skia-Vulkan, so the mpv GL renderer can share the context (§5.3).

**S2 outcome (2026-12-06): no Rust shim needed.** Slint 1.19's own CMake build of `libslint_cpp.so` (Corrosion, `Rust_CARGO_TARGET=aarch64-linux-android`, `SLINT_FEATURE_BACKEND_ANDROID_ACTIVITY`) already exports `android_main`, which initialises the Android backend and calls the C++ `slint_main()`. `libmpvx.so` defines `slint_main()` and uses the ordinary Slint C++ API. Things the build has to do on top of that:

- Set `SLINT_FEATURE_RENDERER_SKIA_OPENGL=ON`. Without it, Skia picks its wgpu (Vulkan) surface first, and the rendering notifier, which only works with GL surfaces, never fires.
- With an external `slint-compiler`, import `Slint::slint-compiler` and include `SlintMacro.cmake`, because `slint_target_sources` is not defined otherwise.
- Set `DEFAULT_SLINT_EMBED_RESOURCES=embed-files`. The Android default references images by absolute host paths.
- Reset `BUILD_SHARED_LIBS=OFF` after `add_subdirectory(slint)`, which force-caches it to `ON` on Android. `mpvx_core` is declared `STATIC` explicitly.
- The `testing` feature works on device: T-ui tests run in the single on-device test process, sharing one testing-backend guard (`tests/support/slint_testing.hpp`).

Touch and IME were not tested (Phase 1 has no input UI). They move to Phase 2.

### 4.3 Native Dependencies (C6)

- **libmpv + ffmpeg + libass + harfbuzz/freetype/fribidi + lua**: built once from mpv-android's `buildscripts/` at a pinned commit (`MPV_ANDROID_REV` in `android/toolchain.env`), output cached in `.deps/android/arm64-v8a/`. Required features: MediaCodec hwdec, AImageReader GL interop (present in the pinned build, S3), `ao` for AAudio/OpenSL ES/AudioTrack.
- **libcurl + OpenSSL**: reuse the OpenSSL from the mpv-android build if present; otherwise build both with the NDK. Pin versions.
- **glaze**: header-only, unchanged.
- Rebuilding deps is a dedicated task (`task android:deps`), never part of the inner loop.

### 4.4 Build Graph & Packaging

```
host: slint-compiler ─┐
CMake (clang-p2996 + NDK sysroot, §4.1; preset android-arm64-*)
   ├─ libslint_cpp.so  (Slint from source via Corrosion; Android backend, Skia-GL, android_main)
   └─ libmpvx.so       (mpvx_core + src/platform/android + generated Slint C++,
                        static fork libc++ with hidden symbols; links libslint_cpp, libmpv)
scripts/android/stage-libs.sh → build/android/jniLibs/arm64-v8a/
   {libmpvx.so, libslint_cpp.so, libmpv.so, libav*.so, libsw*.so, libc++_shared.so}
Gradle (packaging only, no externalNativeBuild)
   └─ jniLibs + Kotlin MpvxActivity → APK
```

Gradle does not invoke CMake: the native build stays under the existing presets and job limits, and Gradle only packages prebuilt libraries.

### 4.5 Presets, ABIs, API Levels, Size

- New presets `android-arm64-debug`, `android-arm64-release`, `android-arm64-hwasan` (inherit an `android-base` that sets `CMAKE_TOOLCHAIN_FILE`, `ANDROID_ABI=arm64-v8a`, `ANDROID_PLATFORM=android-29`, `MPVX_PLATFORM=android`, `MPVX_ENABLE_CLOUD`, `MPVX_BUILD_FUZZERS=OFF`, separate `binaryDir`). An `android-x86_64-debug` preset is optional for emulator UI work.
- **x86_64 (2026-12-31), for testing only:** `PRESET=android-x86_64-debug` makes every `android:` task build for Waydroid and x86_64 emulators (`task android:apk PRESET=android-x86_64-debug` → `build/android/mpvx-debug-x86_64.apk`). It reuses the arm64 compiler and needs its own libc++, libmpv prefix and Rust target, plus `nasm` for ffmpeg's and dav1d's assembly. An APK holds one ABI. Phones and releases stay arm64.
- **minSdk 29** (AAudio, AImageReader, AHardwareBuffer, `getrandom`, `posix_spawn` all available); **targetSdk** = the Play requirement current at release (check at Phase 3).
- `-Wl,-z,max-page-size=16384` on everything we link; `task android:check:align` verifies every `.so` in the APK (including prebuilt libmpv) is 16 KB-aligned (C7).
- Release: LTO, `-ffunction-sections -fdata-sections -Wl,--gc-sections`, strip with unstripped copies kept in `build/<preset>/symbols/` for symbolisation.
- Trim ffmpeg (demuxers/decoders actually needed; no encoders except what staged saves require).

### 4.6 Memory and Parallelism Limits (C8)

All Android build tasks inherit `JOBS` (default 2) and export it to every tool: `cmake --build -j {{.JOBS}}`, `CARGO_BUILD_JOBS={{.JOBS}}`, Gradle `--max-workers={{.JOBS}}` and `org.gradle.jvmargs=-Xmx1536m`, and `MAKEFLAGS=-j{{.JOBS}}` for the mpv-android buildscripts. No task may run with unbounded parallelism.

---

## 5. Runtime Architecture on Android

### 5.1 Process, Entry and Threads

- `MpvxActivity` (Kotlin) `extends NativeActivity` (manifest `android.app.lib_name=mpvx`). It adds only what native code cannot do: SAF intents, `onNewIntent` (VIEW/SEND), window insets, Back dispatch, PiP, keep-screen-on, MediaSession/foreground service binding. Each feature is one JNI-visible method or callback.
- **Threads**: Android main (Java UI) thread · native `android_main` thread (Slint event loop; all Slint calls) · mpv core threads · renderer (GL path: Slint render callback on the Slint thread) · existing worker threads (library scan, cloud, T3 persistence).
- **JNI rules**: one `JniEnv` helper that attaches/detaches per thread; global refs only; every Java→native callback hops to the Slint loop with `slint::invoke_from_event_loop`; every native→Java call that touches UI goes through `Activity.runOnUiThread`. Blocking ports (`FilePicker`) keep today's contract: called from a worker thread, block on a future completed by the activity result, honour `stop_token`.

### 5.2 Lifecycle (C12, C13)

| Event | Required behaviour |
| :--- | :--- |
| `onPause` | Flush watch history **durably**; hide controls; if not in PiP and background playback is off, pause mpv. This pauses whatever was asked for, not only what mpv has confirmed: a file still opening, or a play tap on its way, must not start once the app is hidden. A running Autoplay countdown stops (the end HUD stays). Coming back leaves playback paused. |
| `onStop` / surface destroyed | Slint emits `RenderingTeardown`: free mpv GL render context and FBO textures. mpv keeps decoding audio if background playback is on (foreground service + MediaSession), otherwise stays paused. |
| Surface re-created | `RenderingSetup`: recreate mpv GL context; force redraw of current frame. |
| Process death | No destructors run. Watch history already persists on pause and periodically (watch-history spec §5.7); playlists/queue/config writes are already atomic. State that only lives in memory (current queue position, open view) is snapshotted on `onStop` into `state.toml`. |
| Rotation / resize / fold | Manifest `configChanges` handles orientation, screenSize, smallestScreenSize, screenLayout, density, keyboard, navigation, uiMode, fontScale, locale, layoutDirection, colorMode and touchscreen; no activity recreation, so none of these interrupts playback. |
| Low memory (`onTrimMemory`) | Drop thumbnail caches, shrink demuxer cache. |

### 5.3 Video Pipeline (C9–C11)

#### 5.3.1 Renderer tiers (portable)

`VideoRenderer` becomes an interface with two portable implementations:

1. **`GlVideoRenderer`** — `MPV_RENDER_API_TYPE_OPENGL`, rendering into an FBO texture owned by mpvx inside Slint's `BeforeRendering` notifier (Slint's GL context current; `get_proc_address` from Slint's `NativeOpenGL` API), displayed with `slint::Image::create_from_borrowed_gl_2d_rgba_texture`. mpv's update callback triggers `window().request_redraw()` via the event loop. Works with desktop GL and GLES 3. **Lands on desktop first.**
2. **`SwVideoRenderer`** — today's `renderer.cpp`, unchanged, last-resort tier.

#### 5.3.2 Android decode

- `hwdec=mediacodec` with AImageReader/EGL interop into the GL renderer (zero copy; works per S3, §15.1, with the no-copy simpleperf check still pending); fallback `mediacodec-copy` (GPU still scales/converts); last resort software decode.
- `av_jni_set_java_vm(vm, nullptr)` is called in `mpvx_android_main` **before** `mpv_initialize` (C11).

#### 5.3.3 Phase 4 option: SurfaceView / overlay path

Video in a `SurfaceView` below a transparent Slint surface (`vo=gpu-next` with `wid`, or `vo=mediacodec_embed`) lets the hardware composer scan out video directly and leaves the UI idle during playback — the lowest-power option, and the only one with HDR passthrough. Costs: two-surface window management that the Slint backend does not provide, and no compositing of glass effects *over* live video pixels. Pursue only if §9 power targets are missed.

#### 5.3.4 Renderer policy on Android

- Backend selection moves out of portable `renderer_policy.cpp` into `src/platform/linux/backend_winit.cpp`; Android always uses the Slint Android backend.
- Tier ladder on Android: Skia-GL → FemtoVG-GL → Software UI; video GL → video SW. Phase 1 ships Skia-GL only (`SLINT_FEATURE_RENDERER_SKIA_OPENGL`, §4.2).
- Playback starts only after mpv's render context exists (`GlVideoRenderer::set_ready_callback`), because `vo=libmpv` needs one. The file opens paused and starts 500 ms after the first painted frame: the first paint (shader compilation, texture setup) takes about 100 ms, and starting immediately cost 1–6 dropped frames.
- On `RenderingTeardown` (app in background, screen locked) `set_lost_callback` sets `vid=no` before the render context is freed. mpv runs requests in order, so the track is off before the video output goes away. Freed with the track still selected, mpv counts it as a failed track and ends a file that has no audio ("nothing to play"). The ready callback sets `vid` back to its startup option (normally `auto`) once a new context exists. It does not read `vid` back before the loss: on a quick lock/unlock the second loss read `no` and the video never came back, and the file may have changed while hidden. `video-reload` alone does not bring video back.
- The re-exec crash guard is replaced on Android by a **persisted guard**: write `renderer-guard` (tier, timestamp) before first frame, delete on confirmed first frame; if present at next launch, demote one tier and show a notice.

### 5.4 Audio, Fonts and mpv Profile

- `ao=audiotrack,opensles,aaudio` filtered to what the libmpv build has, AudioTrack first as in mpv-android; request audio focus through the Kotlin layer; pause on `ACTION_AUDIO_BECOMING_NOISY`.
- Not AAudio first: a seek or file change while paused makes mpv's `ao_aaudio` flush the paused stream, and on the reference device `AAudioStream_getTimestamp` then returns `AAUDIO_ERROR_INVALID_STATE` on every callback. `ao_aaudio` keeps its last position, so the delay it reports grows as fast as audio plays and mpv's audio clock (`audio-pts`) stops. Sound continues while video and `time-pos` freeze, also after later seeks. Reproduced with libmpv alone (`vo=null`, `hwdec=no`); OpenSL ES and AudioTrack play on. `debug.mpvx.mpvopts=ao=aaudio` brings AAudio back for testing.
- A short focus loss (`AUDIOFOCUS_LOSS_TRANSIENT`, a call) pauses, and playback resumes when focus comes back if it was playing and play/pause wasn't used meanwhile. Focus back while hidden without background audio: it resumes when the app is in front again. Headphones unplugged or a permanent focus loss (another player) stay paused.
- Play state goes both ways as an explicit value, never a toggle: native reports `Player::wants_playing()` (a file that is opening counts as playing), and the PiP, notification and lock-screen buttons send play or pause (`AppControl::set_playing`), matching the button they drew. A double press, or a button drawn for an older state, can't undo itself.
- libass fonts: no fontconfig. Bundle a fallback subtitle font in the APK, extract to `cache/fonts`, set `sub-fonts-dir`/`osd-fonts-dir`; `/system/fonts` as additional dir.
- `ytdl=no` (C24); `input-default-bindings=no` (unchanged); `demuxer-max-bytes`/`demuxer-max-back-bytes` from `platform::defaults()`.
- `profile=fast` by default. mpv's default scalers cost about 5 ms per 1080p frame on the Mali-G68 reference device, and with them a 1080p60 clip dropped about 50 frames in 30 s. With `fast`, `mpv_render_context_render` averages about 4 ms.
- The pinned libmpv's libplacebo is built without LittleCMS. mpv logs an error at startup, and ICC profiles are unavailable; harmless on phones.

### 5.5 Logging (C14)

- **Phase 1 (no portable changes):** `log_logcat.cpp` creates a pipe, `dup2`s it over fds 1 and 2, and a reader thread forwards lines to `__android_log_write` with tag `mpvx` (stderr lines at WARN). mpv messages (`mpv_request_log_messages`) go to tag `mpv`, Slint diagnostics to `slint`.
- **Later:** portable `mpvx/log.hpp` (`log::info/warn/error` with a category) backed by `LogSink`; replace `std::println(stderr, "[mpvx] …")` call sites incrementally.

### 5.6 Debug Switches (C15)

Phase 1 reads `debug.mpvx.file`, `debug.mpvx.hwdec`, `debug.mpvx.mpvlog` and `debug.mpvx.mpvopts` (comma-separated `key=value` mpv options, for tuning on a device) directly in `entry.cpp`.

Env-var switches become `platform::debug_flag(name)`: Linux reads `MPVX_<NAME>` from the environment; Android reads `debug.mpvx.<name>` via `__system_property_get` (settable with `task android:prop`), plus intent extras for one-shot launches. `MPVX_CLOUD_DEBUG` and `SLINT_BACKEND` move behind this.

---

## 6. Storage & Media Access

### 6.1 App Directories (C16)

| Purpose | Linux | Android | Notes |
| :--- | :--- | :--- | :--- |
| config (`config.toml`, keybinds) | `$XDG_CONFIG_HOME/mpvx` | `filesDir/config` | Settings UI is the primary editor on Android |
| state (`state.toml`, `watch-history.tsv`, accounts, secrets) | `$XDG_STATE_HOME/mpvx` | `filesDir/state` | excluded from backup where secret (§10) |
| data (playlists) | `$XDG_DATA_HOME/mpvx` | `filesDir/data` | included in backup |
| cache (thumbnails, Drive index) | `$XDG_CACHE_HOME/mpvx` | `cacheDir` | may be cleared by the OS; must be safe to lose |
| bulk (staged saves, downloads) | cache | `getExternalFilesDir()/bulk` | not counted against internal storage |
| import drop dir | — | `getExternalFilesDir()/import` | adb-writable without `run-as`; `config.toml` placed here is imported on next launch (debug builds only) |

### 6.2 Local Media (C19)

- **Shared media** (`Movies/`, `DCIM/`, `Download/`): request `READ_MEDIA_VIDEO` (API 33+) / `READ_EXTERNAL_STORAGE` (≤ 32). With that grant, direct file paths to media files work through the FUSE layer, so `LocalSource` and `std::filesystem` scanning remain usable for default roots. Default roots come from `Paths::default_library_roots` (MediaStore volumes).
- **Arbitrary folders** (incl. SD cards, USB-OTG, non-media dirs): `ACTION_OPEN_DOCUMENT_TREE` → persisted URI permission → a new `SafTreeSource : LibrarySource` (Android backend) that enumerates via `DocumentsContract` over JNI. `library_source.hpp` already defines the interface, so the library service is unchanged.
- **Opening `content://`**: mpv cannot read content URIs. `ContentResolver::open(uri)` returns a detached fd, passed as `fdclose://<fd>`. For seeking-heavy containers this is fine (fd is seekable for local providers); non-seekable providers are copied to `bulk` first (rare).
- **`MANAGE_EXTERNAL_STORAGE` is not used** (O1).
- Intents: `ACTION_VIEW` for `video/*`, `audio/*`, and `http(s)` streams; `ACTION_SEND` `text/plain` for shared URLs (Drive links, stream URLs).

### 6.3 File Picker (C17)

`FilePicker` port: Linux = moved `file_dialog.cpp`; Android = `ACTION_OPEN_DOCUMENT` (file) / `ACTION_OPEN_DOCUMENT_TREE` (directory), filters translated from `FileFilter` globs to MIME types. Results are `content://` URIs; `DialogResult.path` becomes a URI string and callers treat it through `ContentResolver` (identity on Linux). `DialogStatus::Unavailable` never occurs on Android.

### 6.4 Media Identity (C20)

Watch history, playlists and the queue key items by canonical path today. Introduce a portable `MediaKey` normaliser: local paths stay canonical paths; `content://` URIs normalise to `content://<authority>/<document-id>` (document IDs are stable across sessions for persisted tree grants); `gdrive://` unchanged. Migration is a no-op on desktop. Moving a file between SAF trees loses its resume point — acceptable, documented.

---

## 7. Cloud on Android

### 7.1 TLS (C23)
libcurl gets `CURLOPT_CAPATH=/system/etc/security/cacerts` (OpenSSL hashed-dir format) via a portable `HttpOptions::ca_path` set by the platform; a bundled `cacert.pem` is the fallback if the system dir is unreadable on a device.

### 7.2 OAuth (C22)
- Desktop keeps PKCE + loopback (`LoopbackListener`).
- Android: Google discourages loopback redirects for mobile client types. Preferred: an Android OAuth client and the native **Authorization API** (Kotlin) returning an auth code/refresh-capable grant for the Drive scopes; the portable token code (`token_provider`, exchange, refresh) is reused, only the "obtain authorization code" front-end differs (`OAuthFrontEnd` hook in `AppPorts`). Interim fallback for development: loopback flow with a Custom Tab (works while the process stays alive in the background).

### 7.3 Secrets (C21)
`FileSecretStore` in `filesDir/state/cloud-secrets.json`, with the payload encrypted by an AES-GCM key held in Android Keystore (non-exportable). `DbusSecretStore` is Linux-only. `cloud-secrets.json` is excluded from backup and device transfer (§10).

### 7.4 yt-dlp (C24)
Not available on Android in v1: `caps::ytdlp = false`, `ytdlp_spawn.cpp` not compiled, yt-dlp config fields hidden (`cfg::platforms{desktop}`), UI affordances that need it are absent via `@platform` stubs. `parse_info_json`/`plan_transfer` stay portable for a possible later backend (e.g. an embedded Python runtime).

### 7.5 Background Transfers (C25)
Transfers continue only under a foreground service of type `dataSync` with a progress notification; on metered networks they pause unless allowed (`NetStatus`). Drive sync rescans run on foreground/resume, not in the background, in v1.

---

## 8. UI Compatibility

### 8.1 Touch mode
`Theme.touch-mode` (portable global, set at startup): minimum 48 dp hit targets, larger spacing, no hover dependencies. The lint (`scripts/lint-ui.py`) gains a rule flagging `TouchArea`s smaller than the touch minimum in components marked touch-reachable.

### 8.2 Hover and pointer assumptions
Controls revealed on hover become tap-to-toggle with auto-hide; tooltips become long-press. `has-hover` checks get a `touch-mode` alternative.

### 8.3 Gestures (Android `PlayerGestures`)
Horizontal drag = seek (with preview time), vertical drag left/right half = brightness/volume, double-tap left/right = ∓10 s, pinch = zoom/pan (`video-zoom`/`video-pan-*`), long-press = 2× speed while held. Use Slint's built-in gesture handlers where 1.19 provides them, otherwise implement on `TouchArea` pointer events.

### 8.4 Insets, keyboard, density
- Safe-area insets (cutout, status bar, gesture bar) come from Kotlin `WindowInsets` into a portable `Theme.safe-area` global (works regardless of Slint backend support).
- Soft keyboard for search/URL/settings text fields: verify IME behaviour with the Slint Android backend in S2.
- Density: Slint logical pixels × device scale factor; desktop sizes are re-validated at 360–430 dp phone widths and 600–900 dp tablet widths.

### 8.5 Back button
Kotlin `OnBackPressedDispatcher` → JNI → a portable `back-requested` callback that runs the same handler as Escape (close popover → close settings → leave fullscreen player → minimise to picker → default back behaviour).

### 8.6 Mini player → PiP
On Android, the in-window mini overlay (`mini-overlay`, `mini-pill`, `mini-corner-guides`) is replaced via `@platform` by native Picture-in-Picture (auto-enter on Home while playing, `setAspectRatio` from video size, remote actions play/pause/next). Desktop behaviour unchanged.

### 8.7 Keyboard-centric features
Keybinds editor and keycaps are desktop `@platform` components. Hardware keyboards on Android still receive the default keymap (portable `keymap.cpp`) so tablets with keyboards work. Android TV/D-pad navigation is out of scope but the focus order should not be broken gratuitously.

### 8.8 Glass effects on mobile GPUs
Translucent layers and drop-shadows are measured in Phase 4 (GPU frame time via Perfetto). A `Theme.reduced-effects` mode (flat surfaces, no shadows) is enabled under thermal pressure (§9) and as a setting.

---

## 9. Efficiency & Power Budget

**Targets** (mid-range 2023+ arm64 phone, 1080p H.264/HEVC local file, screen at 50 %, controls hidden):

| Metric | Target |
| :--- | :--- |
| Dropped frames (1080p60, 10 min) | 0 after warm-up |
| UI frames rendered while controls hidden | GL path: = video fps (composited); overlay path: ~0 |
| CPU (all cores, avg) | ≤ 15 % on GL + mediacodec path |
| Cold start to picker visible | ≤ 1.5 s |
| Cold start to first frame from VIEW intent | ≤ 1.0 s |
| Resident memory during playback | ≤ 250 MB |

**Measures:**
- Zero-copy hwdec into GL (§5.3); software UI/video only as fallbacks.
- `ANativeWindow_setFrameRate` to the content frame rate so 90/120 Hz panels drop to 24/30/60 during playback.
- No running Slint animations or timers when controls are hidden; audited with a "frames while idle" counter exported by the renderer (exists conceptually as `frames_rendered_`).
- Thermal: poll `AThermal_getCurrentThermalStatus` (API 30+) / listener; at MODERATE enable `reduced-effects`, at SEVERE also lower `scale`/disable deband-like filters.
- Demuxer cache on Android: forward 64 MiB, back 16 MiB by default (desktop unchanged); halved on `onTrimMemory`.
- Keep screen on only while actually playing; release on pause.
- Network: Drive streaming read-ahead respects `NetStatus::metered`.

---

## 10. Security & Privacy (C31)

- `android:dataExtractionRules`/`fullBackupContent` exclude `state/cloud-secrets.json`, `state/cloud-accounts.json` tokens, and caches from cloud backup and device-to-device transfer.
- Only `MpvxActivity` is exported (for VIEW/SEND intents); services and providers are not exported.
- `usesCleartextTraffic=false` except as explicitly needed for user-entered `http://` streams (network security config allows cleartext only for media URLs the user opens, not for Google APIs).
- `debuggable` only in debug builds; `run-as`-based tasks refuse to run against release builds (task precondition).
- Release signing keys are never stored in the repo; `task android:apk:release` reads them from environment/keystore path variables and fails if absent.

---

## 11. Testing Strategy

### 11.1 Test tiers

| Tier | What | Where it runs | How |
| :--- | :--- | :--- | :--- |
| T-unit | Existing Catch2 portable tests (player, library, watch history, config, reflect, queue, playlists, cloud with fake Google) | Desktop **and** device | Device: test binary pushed to `/data/local/tmp`, run via `adb shell` — no APK needed |
| T-ui | Headless Slint UI tests (`slint::testing`) | Desktop and device (the Android Slint build includes the testing backend, S2) | same as T-unit |
| T-contract | `tests/platform/contract/*` — each port's behavioural contract (paths exist and are writable, picker cancel semantics via fake, URL opener rejects non-http(s), secret round-trip, content open of a pushed file) | Desktop against Linux backend; device against Android backend | Device: JNI-dependent contracts run inside the app via a debug-only self-test intent (`--ez mpvx.selftest true`), results written to `getExternalFilesDir()/selftest.xml` and pulled |
| T-platform | Backend-specific tests (`tests/platform/linux/test_file_dialog.cpp`, D-Bus secret fakes) | Own platform only | moved out of the portable list (C33) |
| T-bench | Playback benchmarks over pushed clips: dropped frames, CPU, idle UI frames, startup times | Device | `task android:bench` → JSON in `build/android/bench/` |
| T-fuzz | Config/chord fuzzers | Desktop only | unchanged |
| T-san | ASan/UBSan desktop; HWASan on device | both | `dev-sanitize`; `android-arm64-hwasan` + `wrap.sh` |

### 11.2 Test data on device (C32)
`MPVX_TEST_DATA_DIR` becomes a default that can be overridden at runtime (`--data-dir` CLI arg or `MPVX_TEST_DATA_DIR` env var, which *does* work for executables started via `adb shell`). `task android:test` pushes `tests/data` and generated clips to `/data/local/tmp/mpvx-test/` once (cached by checksum).

### 11.3 Gate
`task check` = lint (`check:platform`, `lint-ui.py`, format check) + desktop build/test + Android build + `check:symbols` + `check:align`. `task android:check` additionally runs device tiers when a device is attached.

---

## 12. Debugging & Profiling (all via Task, §13)

| Need | Mechanism |
| :--- | :--- |
| Logs | `logcat --pid=<app pid>` filtered to tags `mpvx`, `mpv`, `slint`, `AndroidRuntime`, `DEBUG`, `libc`; colourised; optional save to `build/android/logs/<ts>.log` |
| Native crashes | `logcat -b crash` + latest tombstone (`adb bugreport` excerpt when not root) symbolised with `ndk-stack -sym build/<preset>/symbols` |
| Debugger | LLDB: push NDK `lldb-server`, start it through `run-as` with a unix-abstract socket, `adb forward`, attach host `lldb` with symbol search path set; option to wait-for-debugger at launch (`am start -D`) |
| Memory errors | HWASan build installed with `wrap.sh` (arm64, Android 14+) |
| CPU profile | `simpleperf record --app <id> -g --duration N` → pull → `report_html.py`/flame graph in `build/android/profile/` |
| System trace | Perfetto with a checked-in config (`android/perfetto/playback.pbtxt`: sched, freq, gfx, thermal, `ATRACE` tags) → `.perfetto-trace` pulled for ui.perfetto.dev |
| Memory | `dumpsys meminfo <id>` snapshots before/after playback |
| Battery | `dumpsys batterystats --reset` → playback session → dump for Battery Historian |
| Screen | `screencap` (PNG into `build/android/shots/`), `screenrecord`, scrcpy mirroring |
| Toggles | `setprop debug.mpvx.<flag>` (§5.6) |
| Wireless | `adb pair` / `adb connect` helpers |

UI-launching tasks (`android:run`, `android:open`, `android:mirror`, `android:bench`) are tagged **[interactive]** in their `desc`; automation and agents must obtain the maintainer's go-ahead before running them, matching the existing desktop policy of not opening windows unasked.

---

## 13. The Taskfile as the Source of Truth (C34)

### 13.1 Principles
1. **Every** build, package, install, run, debug, test, profile and device-maintenance action is a Task task. Specs, README and agents reference task names only.
2. Tasks are **parameterised, not free-form**: no generic passthrough such as `android:shell -- <anything>`. Read-only diagnostics get named tasks.
3. **Pinned inputs** in `android/toolchain.env` (loaded with `dotenv:`): `NDK_VERSION`, `ANDROID_SDK_ROOT`, `BUILD_TOOLS`, `PLATFORM_API`, `JDK_VERSION`, `RUST_TOOLCHAIN`, `MPV_ANDROID_REV`, `APP_ID`, `REFLECT_TOOLCHAIN`.
4. **Device safety**: every adb call goes through one var `ADB: adb {{if .SERIAL}}-s {{.SERIAL}}{{end}}`; a shared precondition fails if more than one device is attached and `SERIAL` is unset. `run-as` tasks precondition on a debug build being installed.
5. **Destructive tasks** (`android:clear-data`, `android:uninstall`, `android:deps:clean`, `clean:all`) use Task's `prompt:`.
6. **Bounded parallelism** everywhere (§4.6).
7. **Idempotent and cached**: `sources:`/`generates:`/`status:` so repeat runs are cheap (`android:deps`, `android:push-media`).
8. Android tasks live in `taskfiles/android.yml`, included from `Taskfile.yml` under the `android:` namespace; shared checks under `check:`. Relies on Task's `includes:`, `dotenv:`, `preconditions:`, `requires:` and `prompt:` (all present in the installed 3.54).

### 13.2 Task catalogue

| Task | Purpose | Notes |
| :--- | :--- | :--- |
| `android:doctor` | Verify SDK/NDK/JDK/Rust/adb/reflection toolchain versions against `toolchain.env`; print fixes | no side effects |
| `android:setup` | Install pinned SDK components, NDK, Rust target, host `slint-compiler` | `prompt:` (downloads GBs) |
| `android:deps` | Build/fetch libmpv, ffmpeg, curl, OpenSSL into `.deps/android/` | cached; `JOBS` |
| `android:deps:clean` | Remove `.deps/android/` | `prompt:` |
| `android:configure` / `android:build` | CMake preset (`PRESET=android-arm64-debug` default; `android-x86_64-debug` for Waydroid); Slint's Rust is built through Corrosion | `JOBS` |
| `android:apk` / `android:apk:release` | Gradle packaging; release needs signing vars | |
| `android:check:align` | 16 KB alignment of every `.so` in the APK | |
| `android:deploy` | `android:apk`, then `android:install`; checks for a device before building | keeps app data |
| `android:install` | `install -r -t --streaming` (`--incremental` when supported) | |
| `android:push-lib` | Debug hot-swap of `libmpvx.so` via `run-as` into `filesDir/dev/` (debug loader prefers it) | debug only |
| `android:run` | `am start` launcher activity | [interactive] |
| `android:open FILE=…` | `am start -a VIEW -d <uri> -t video/*` | [interactive] |
| `android:stop` | `am force-stop` | |
| `android:log` / `android:log:save` | filtered logcat (§12) | |
| `android:crash` | crash buffer + symbolised tombstone | |
| `android:debug` | LLDB attach (`WAIT=1` for launch-time) | |
| `android:test` | push + run T-unit/T-ui binaries, pull JUnit XML | |
| `android:selftest` | run T-contract in-app, pull results | [interactive] (shows UI briefly) |
| `android:bench` | T-bench over pushed clips | [interactive] |
| `android:push-media` | generate clips via `scripts/make-queue-clips.sh`, push to `/sdcard/Movies/mpvx-test/`, trigger media scan | cached |
| `android:push-config FILE=…` | copy a `config.toml` into the import drop dir | |
| `android:pull-state` | tar app-private state via `run-as` into `build/android/state/<ts>/` | debug only |
| `android:clear-data` | `pm clear` | `prompt:` |
| `android:uninstall` | `uninstall` | `prompt:` |
| `android:prop NAME=… VALUE=…` | `setprop debug.mpvx.<name>` from an allowlist of flags | |
| `android:screenshot` / `android:record` / `android:mirror` | screencap / screenrecord / scrcpy | mirror is [interactive] |
| `android:profile:cpu` / `:trace` / `:mem` / `:battery` | simpleperf / Perfetto / meminfo / batterystats | |
| `android:sanitize` | HWASan preset build + install with `wrap.sh` | |
| `android:devices` / `android:wifi` | list devices / pair-connect | |
| `check:platform` / `check:symbols` / `check` | leakage lint, symbol audit, full gate | §3.7, §11.3 |

Desktop tasks (`build`, `test`, `run`, …) keep their names; `test` runs portable + Linux contract + Linux platform tests.

### 13.3 Enforcement for agents and humans
- Project `.claude/settings.json`: allow `Bash(task:*)`; **deny** `Bash(adb:*)`, `Bash(fastboot:*)`, `Bash(./gradlew:*)`, `Bash(gradle:*)`, `Bash(sdkmanager:*)`; keep raw `cmake`/`cargo` on ask. Tasks themselves call adb, so the allowlist routes all device access through reviewed commands.
- `scripts/` scripts that touch devices are only invoked by tasks; their headers say so.
- New device operations are added as tasks in a reviewed change, never run ad hoc.

---

## 14. Phases & Exit Criteria

| Phase | Scope | Exit criteria |
| :--- | :--- | :--- |
| **0 — Desktop refactor** (no Android code) — partly done, §14.2 | Ports + `src/platform/linux/`; move XDG resolvers, file dialog, xdg-open, D-Bus secrets, yt-dlp spawn; split `main.cpp` → `app::run`; `@platform` UI path with desktop stubs; `caps.hpp`; `cfg::platforms`; `check:platform`; portable `GlVideoRenderer` on desktop; logging facade optional. **Spikes S1, S2 run in parallel.** | Desktop behaviour unchanged; full test suite green; `check:platform` passes; GL renderer default on desktop with SW fallback; S1 confirms clang-p2996 (A) or triggers the contingency; S2 decision recorded in §1.4. |
| **1 — Hello video** ✅ 2026-12-06 | clang-p2996 toolchain (§4.1); `android:doctor/setup/deps/build/apk/install/log/test`; ~~Rust shim~~ (not needed, §4.2); Kotlin `MpvxActivity` minimal; logcat sink; hardcoded file playback through GL renderer + mediacodec (S3). | T-unit green on device via `android:test`; APK plays a pushed 1080p file at 0 dropped frames; `check:symbols` and `check:align` pass. |
| **2 — Usable local player** | Paths, SAF picker, `SafTreeSource`, content fds, VIEW/SEND intents, `MediaKey`, lifecycle (§5.2), touch mode, gestures, insets, Back, PiP, keep-screen-on. | Library browse + resume works across process death; T-contract green on device; usable one-handed on a phone. |
| **3 — Cloud & background** | CA path, Android OAuth front-end, Keystore secrets, foreground services (playback, dataSync), MediaSession, metered policy, backup rules. | Drive browse/stream/save on device; playback continues with screen off and lock-screen controls; secrets absent from backups. |
| **4 — Performance & release** | §9 targets via simpleperf/Perfetto/batterystats, `reduced-effects`, frame-rate hints, size trimming, release signing, optional SurfaceView path. | §9 targets met on reference device; release APK built by `android:apk:release`. |

### 14.1 Status (2026-12-06)

Reference device: Samsung Galaxy A25 (Android 16 / API 36, Mali-G68, 4 KB pages).

**Phase 1: exit criteria met.**

| Criterion | Result |
| :--- | :--- |
| T-unit green on device (`task android:test`) | 272 test cases: 270 passed, 2 skipped (XDG-only, tagged `[linux]`); 18,668 assertions |
| Pushed 1080p file at 0 dropped frames | H.264 1080p60, 30 s: `frame-drop-count=0` in two consecutive runs. HEVC 1080p60, 30 s: 0. Both `hwdec-current=mediacodec`, `decoder-frame-drop-count=0` |
| `check:symbols` | No leakage, desktop binary and `libmpvx.so` |
| `check:align` | 11/11 libraries 16 KB aligned |
| Background → foreground (C12) | No crash; the render context is recreated and video resumes |

Deviations from the Phase 1 scope:

- No Rust shim: `android_main` comes from `libslint_cpp.so` (§4.2). `MpvxActivity` is a minimal Kotlin activity that loads `libmpvx.so`.
- adb runs through a host wrapper set in the gitignored `android/local.env` (`ADB_BIN`), because the build runs inside a toolbox.
- mpv-android's ffmpeg recipe is patched to add `--enable-indev=lavfi`, which 13 player tests need for synthetic sources. A stamp file (`<rev>+lavfi-indev`) makes `android:deps` rebuild when the recipe changes.
- The app creates `files/import` itself. `android:push-media` refuses to push when the folder is missing or owned by `shell`, because the app cannot enter a folder created by adb.

Phase 0 work done for Phase 1: `compat.hpp` (§4.1); per-compiler reflection flags; `src/platform/{linux,android}/` with the paths, URL opener and file-dialog moves; `PlayerOptions::{ytdl,terminal_log}`; portable `GlVideoRenderer` (built on desktop, wired only on Android); logcat sink; `check:symbols`. Also a real race fixed in `SwVideoRenderer`: a frame could be delivered after `suspend_output()` returned (now a mutex barrier).

Desktop (GCC 16, `dev-debug`) after the Phase 1 changes: builds; 359 of 360 tests pass. The failure is pre-existing and machine-specific: `history_key_for` resolves `/home` to `/var/home` through a symlink (`tests/test_library.cpp:287`).

### 14.2 Pending Work (as of 2026-12-06)

**Recommended next:** verify Phase 2 on the reference device (§14.3), then the rest of Phase 0 (`check:platform`, Linux-only modules, desktop GL default).

**Phase 1 carry-overs**

| Item | Notes |
| :--- | :--- |
| `aimagereader: Failed to render buffer: No such file or directory` at end of file | Harmless (playback has ended) but unexplained. |
| `compat.hpp` over the 50-line S1 budget | 124 lines, plus about 20 at call sites (§4.1). Delete the stand-ins once the fork's libc++ ships `std::inplace_vector` and `std::function_ref`. |
| No CPU copy in the mediacodec path (S3) | Confirm with simpleperf; moved to Phase 4 profiling. |
| `task check` | §16 relies on it building desktop GCC and Android clang-p2996 on every change; it does not exist yet. Only `check:symbols` and `android:check:align` do. |

**Phase 0 remaining**

1. ~~Split `main.cpp`~~ Done for Phase 2: `src/app/app_run.cpp` (`app::run(AppPorts&, AppArgs)`), `src/platform/linux/main.cpp`, and the Android `entry.cpp` call it (§14.3).
2. ~~The `@platform` Slint path~~ Done for Phase 2: `ui/platform/{desktop,android}/index.slint`, passed as `LIBRARY_PATHS platform=` to both Slint targets. The LSP needs `libraryPaths: {"platform": "ui/platform/desktop"}` in the editor's Slint settings; `slint-project.json` has no field for it.
3. `cfg::platforms` and platform-aware config defaults (§3.4). The annotation is done (`cfg::android_only`, `cfg::desktop_only`; `schema::fields_of` skips the field, so it is neither in Settings nor read or written, and a key already in the file is kept). Still to do: marking the desktop-only fields (yt-dlp, renderer, keybinds) and platform-aware defaults.
4. The `check:platform` lint (§3.7).
5. Move the D-Bus secrets and the yt-dlp spawn to `src/platform/linux/`.
6. The portable logging facade, `mpvx/log.hpp` (§5.5).
7. `GlVideoRenderer` as the desktop default with `SwVideoRenderer` as fallback. The app now sees one `app::VideoOutput` interface (`src/app/video_output_{sw,gl}.cpp`, picked by `caps::gl_video`), so the switch is a CMake change. Blocker unchanged: Slint allows one rendering notifier per window, and `RendererBoot::attach` already registers one; they need to share it.
8. ~~`platform::debug_flag(name)`~~ Done: `include/mpvx/platform/debug_flag.hpp`; the `MPVX_DEBUG_*` switches in `app_run.cpp` use it (Android: `debug.mpvx.debug_*`). `MPVX_CLOUD_DEBUG` and `SLINT_BACKEND` still read the environment.
9. The persisted renderer crash guard for Android (§5.3.4).

**Phase 2: usable local player:** implemented, not yet verified on a device. See §14.3.

**Phase 3: cloud and background** (scope in §14)

- CA path (§7.1), Android OAuth front-end (§7.2, needs decision O5), Keystore secrets (§7.3).
- Foreground services for playback and data sync, MediaSession, metered-network policy, backup rules (§7.5, §10).
- curl and OpenSSL for Android: the Phase 1 build has `MPVX_ENABLE_CLOUD=OFF` and builds neither (§4.3).

**Phase 4: performance and release** (scope in §14)

- §9 targets measured with simpleperf, Perfetto and batterystats, including the S3 no-copy check.
- `reduced-effects` for the glass UI, frame-rate hints, APK size (78 MB debug in Phase 1), release signing and `android:apk:release`.
- Optional SurfaceView path (§5.3.3) if the power targets are missed.
- Tasks deferred from Phase 1: `debug` (lldb), `selftest`, `bench`, `profile:*`, `sanitize`, `push-lib`, `pull-state`, `wifi`, `mirror`, `record`.

### 14.3 Phase 2 Status (2026-12-06)

**Implemented; the interactive checks are pending.** Automated results on the reference device:

| Check | Result |
| :--- | :--- |
| T-unit, T-ui, T-contract on device (`task android:test`) | 277 test cases: 275 passed, 2 skipped (XDG-only, `[linux]`); 18,700 assertions |
| Desktop (GCC 16, `dev-debug`) | 364 of 365 pass; the failure is the pre-existing `/home` → `/var/home` symlink test (§14.1) |
| `check:symbols`, `android:check:align` | No leakage; 11/11 libraries 16 KB aligned |

On the device, driven by tasks only (no touch input), 2026-12-06:

| Check | Result |
| :--- | :--- |
| Safe-area insets | Pass: nothing under the status bar or the gesture bar |
| VIEW intent, `file://` (`android:open`) | Pass: plays with `mediacodec` |
| Process death during playback (`android:process-death`) | Pass: the relaunch opens the library; Continue Watching shows the video with the right time left; opening it logs `resuming at …` |

Fixed during these checks:

- mpv refused the custom `content` stream protocol (FFmpeg already has one); `content://` now goes through FFmpeg's protocol (table above).
- A recreated activity replayed its launch intent and asked for the media permission again: both now happen on a fresh start only.
- The sidebar, remembered open, covered 60% of a phone screen: touch mode starts with it closed.
- `setPictureInPictureParams` failed at start (aspect 0 before a video): skipped until the video size is known; clamped inside 1:2.39–2.39:1 after rounding.
- `make-media-clips.sh` adds a 5 min clip: the 30 s clips are "watched" before a process-death check can kill them.
- Slint 1.19's Android backend aborts on `ACTION_SCROLL` (`MotionAction::Scroll => todo!()`): any mouse wheel or touchpad scroll, including one sent through screen mirroring, crashed the app. Fixed in `patches/slint/0001-android-handle-scroll-motion-events.patch` (wheel → `PointerScrolled`, 60 px a step as on winit), which `build-deps.sh` applies to the Slint checkout. Worth sending upstream.
- Settings rows under 520 px (a phone) squeezed the label and help into a sliver beside the control, a letter or two per line. Every control except a switch now goes under its label on a narrow row (`SettingControl` in `setting-row.slint`), and the folder list fills the row.
- The debug switches were compiled out of the debuggable APK (RelWithDebInfo defines `NDEBUG`). They now depend on `MPVX_DEBUG_SWITCHES`, on for Debug builds and `android-arm64-debug`; `android:prop` accepts `debug_*` names, and `debug_settings` takes any page name (`library`).

Still needs touch input (maintainer): the steps below.

Prerequisites taken from Phase 0:

- `main.cpp` → `src/app/app_run.cpp` (`app::run(AppPorts&, const AppArgs&)`), `src/platform/linux/main.cpp` (renderer policy, CLI) and `src/platform/android/entry.cpp` (Android ports). Android now runs the whole app: library, settings, queue, playlists.
- `AppPorts` differs from §3.5. Platform → app: `boot_renderer` (desktop only), `adjust_player_options`, `register_protocols`, `source_factory`, `touch_mode`. App → platform: `playing_changed`, `video_aspect_changed`, `player_view_changed`, `adjust_brightness`. Platform → running app: `AppControl` (`open`, `app_paused`, `app_stopped`, `trim_memory`, `pip_changed`, `pause`, `set_playing`, `default_root_changed`). The picker and URL opener stay link-time ports.
- `app::VideoOutput`: one interface over `VideoRenderer` (desktop) and `GlVideoRenderer` (Android). `GlVideoRenderer` gained output gating (`set_output_enabled`, `render_latest`) and a per-frame callback for `has-video`.
- `@platform` Slint path and `platform::debug_flag` (§14.2).

Phase 2 scope:

| Item | Implementation |
| :--- | :--- |
| App directories (§6.1) | From `MpvxActivity`; `bulk` is `externalFilesDir/bulk`. Default library root: the shared Movies folder once `READ_MEDIA_VIDEO` is granted (asked at first start), else `externalFilesDir/import`. A later grant rebuilds the library (`default_root_changed`). |
| SAF picker (§6.3) | `file_dialog_saf.cpp` → `MpvxActivity.openDocument` (`ACTION_OPEN_DOCUMENT` / `_TREE`), result via `nativeOnPickerResult`; the grant is persisted. Filters map to MIME types with the portable `picker_mime_types()`. |
| `content://` (§6.2) | FFmpeg's built-in `content` protocol (`--enable-jni`), which calls `ContentResolver.openFileDescriptor` itself; `entry.cpp` hands it the application Context (`av_jni_set_android_app_ctx`). Every mpv handle (player and thumbnail extractors) gets it, the URI stays the playback URI everywhere, and seeking works. This replaces the `fdclose://` plan. A custom `mpv_stream_cb` protocol can't be used: mpv refuses to register a protocol name FFmpeg already has. The library's own reads use `open_content_fd`. |
| `SafTreeSource` (§6.2) | `saf_tree_source.cpp` over `DocumentsContract` (`listChildren`, `documentInfo`, `documentPath`, `treeAvailable`). The library sends any non-path root URI and unrooted `content://` folders to the source factory. |
| `MediaKey` (§6.4) | `content_media_key()` in `history_key_for()`: SAF document URIs, by tree or single grant, become `content://<authority>/<document-id>`. |
| VIEW/SEND intents (§6.2) | Manifest filters for `content`/`file` video and audio, `http(s)` streams, `SEND` text and video. Targets go to `AppControl::open` (`onNewIntent`) or `AppArgs` (launch). |
| Lifecycle (§5.2) | `onPause`: progress flushed, playback paused unless in PiP. `onStop`: progress, config and `state.toml` written. `onTrimMemory`: demuxer cache halved. |
| Touch mode (§8.1) | `Theme.touch-mode`; no window controls; no minimum window size. |
| Gestures (§8.3) | `ui/platform/android/index.slint` `PlayerGestures`: tap toggles controls, double tap on the side thirds seeks ∓10 s, horizontal drag seeks on release, vertical drag sets volume (right) or window brightness (left), long press plays at 2×, pinch zooms (`ScaleRotateGestureHandler`). |
| Insets, Back, IME (§8.4, §8.5) | From Slint's Android backend, not Kotlin: `Window.safe-area-insets` (the window shell is inset in touch mode), `Key.Back` (handled as the Back action in `KeyController`; unhandled, the activity finishes), and the soft keyboard. |
| PiP (§8.6) | Auto-enter on API 31+ (`onUserLeaveHint` below), aspect from the video, a play/pause remote action. The in-window mini player stays; in PiP only the video is drawn (`in-pip`). |
| Keep screen on (§9) | Only while playing. |
| Audio (§5.4) | Audio focus requested on play; focus loss and `ACTION_AUDIO_BECOMING_NOISY` pause; after a short loss (a call) playback resumes. |
| Background audio (§5.4) | `playback.background_audio` (Android only, off by default): locking the screen or leaving the app keeps the sound playing. Off: a headphones button in the player controls does it once (resumes a paused video, holds off PiP, `moveTaskToBack`) until the app is back in front. While hidden, `PlaybackService` (foreground service, `mediaPlayback`) keeps the process from being frozen; its `MediaSession` gives the notification and lock screen play/pause. Its title and play state live in the service's companion, so changes made while it starts are kept, and a stop that comes before `startForeground` runs right after it. The video track is switched off with the surface and back on on return (§5.3.4). Swiping the app from Recents stops playback. |
| Subtitle fonts (§5.4) | No bundled font: the pinned libass uses fontconfig, so `fonts_android.cpp` writes a `fonts.conf` for `/system/fonts` (cache under `cacheDir`) and sets `FONTCONFIG_FILE`. |
| T-contract (§11.1) | `tests/platform/contract/test_ports_contract.cpp` (paths, debug switches), run by `task test` and `task android:test`. The test binary sets app directories under `$TMPDIR`. |
| Tasks | `android:open FILE=…` and `android:process-death`, both `[interactive]`. |

Deviations and limits:

- The 500 ms start gate of Phase 1 (§5.3.4) is gone: the shared play path starts at once, so the first second may drop 1–6 frames.
- The GL path has no CPU copy of the last frame, so resume stills of the watch history are not captured on Android; library thumbnails still come from the extractors.
- Continue Watching resolves `content://` entries through tree roots only. Files opened with the single-file picker or an intent resume when opened again, but don't show in Continue Watching.
- Spike S4 has not run. With the media permission the shared Movies folder is a plain path root (`LocalSource`), which S4 has to confirm.

Verification (maintainer, on the reference device):

1. `task android:apk`, `task android:install`.
2. `task android:run`: grant media access; browse the library; add a folder with the folder picker; play; check gestures, Back, rotation and the soft keyboard in search.
3. Home while playing: PiP with play/pause. Unplug headphones: playback pauses.
4. Share a video from another app (a `content://` URI), and open one with the file picker.

**Decisions needed (§1.4):** O1 distribution channel, O2 form factors, O3 final application ID (placeholder `dev.mpvx.player`), O5 Google sign-in model (before Phase 3).

---

## 15. Spikes

| ID | Question | Method | Pass criteria |
| :--- | :--- | :--- | :--- |
| **S1** | Does clang-p2996 (favoured option A) build the reflection code for Android? | §4.1: clang-p2996 + its libc++ on `mpvx_core` + config/reflect tests, host and `aarch64-linux-android` | compiles with < 50 lines portable change; tests pass; C++26 library audit clean |
| **S2** | Can the Slint C++ API run on Slint's Android backend via a Rust shim with a single `i-slint-core`? Does IME work? Is the testing backend available? | minimal shim + one `.slint` window + text input, on device | window renders via GLES, touch + IME work, `slint::invoke_from_event_loop` from a C++ thread works |
| **S3** | Does the pinned libmpv build support `hwdec=mediacodec` zero-copy with the OpenGL render API inside Slint's GLES context? | GL renderer prototype on device with a 1080p HEVC clip | `hwdec-current=mediacodec`, 0 dropped frames, no CPU copy in simpleperf |
| **S4** | Do direct paths under `/sdcard/Movies` work for scanning and mpv opening with `READ_MEDIA_VIDEO` on API 33–35? | pushed clips, scan + play | all clips listed and playable without SAF |

### 15.1 Spike outcomes (2026-12-06)

| ID | Outcome |
| :--- | :--- |
| **S1** | **Pass.** Details in §4.1. Host: 280/281 tests pass with clang-p2996 + its libc++; the one failure is the pre-existing `history_key_for` test, which also fails under GCC on this machine (`/home` is a symlink to `/var/home`). Android aarch64 compiles and runs the full suite on device (§14.1). Library audit (C3): only `std::inplace_vector` and `std::function_ref` were missing. |
| **S2** | **Pass, without the shim.** Details in §4.2. GLES rendering via Skia-GL, the testing backend and `invoke_from_event_loop` all work. Touch and IME untested (Phase 1 has no input UI), moved to Phase 2. |
| **S3** | **Pass.** `hwdec-current=mediacodec` with the AImageReader interop, rendered by `GlVideoRenderer` in a private EGL context shared with Slint's. H.264 and HEVC 1080p60 play with 0 dropped frames (§14.1). The simpleperf "no CPU copy" check is not done yet; it moves to Phase 4 profiling. |
| **S4** | Not run (Phase 2). |

---

## 16. Risk Register

| Risk | Likelihood | Impact | Mitigation |
| :--- | :--- | :--- | :--- |
| clang-p2996 fork stalls (S1 passed 2026-12-06) | Low–Medium | High | Pin the fork commit; contingency C then B (§4.1); keep `compat.hpp` small so a compiler switch stays cheap |
| ~~Slint C++ + Android backend integration blocked (S2)~~ | Retired | — | S2 passed without a shim (§4.2). Remaining: touch and IME untested until Phase 2 |
| ~~mediacodec GL interop unavailable (S3)~~ | Retired | — | S3 passed (§15.1); `mediacodec-copy` stays the fallback |
| `main.cpp` split destabilises desktop | Medium | Medium | Mechanical moves in small commits, tests after each, no behaviour changes in Phase 0 |
| Two compilers drift (desktop GCC 16 vs Android clang-p2996) | Medium | Medium | `task check` builds both on every change (not written yet, §14.2) |
| Glass UI too heavy for mid-range GPUs | Medium | Low–Medium | `reduced-effects`, thermal fallback |
| Play policy changes (target API, storage, background services) | High over time | Medium | Pin in `toolchain.env`; re-check at each phase gate |
