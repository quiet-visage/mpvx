# mpvx

A high-performance, modern media player desktop application built with **C++26**, **Slint UI**, and **`libmpv`**.

---

## Features

- **Modern C++26**: Built with the latest C++26 standard (`-std=c++26 -freflection`, GCC 16+), utilizing `std::println`, `<expected>`, concepts, and designated initializers.
- **Slint UI Frontend**: Reactive, declarative, and hardware-accelerated user interface featuring a dark theme, auto-hiding playback controls, progress seeking, and volume control.
- **libmpv Backend**: Robust media playback engine for seamless local and remote video/audio playback.
- **Plugins**: Separate, sandboxed programs in any language that talk JSON-RPC with mpvx. Settings installs and updates them from a signed list or a GitHub release, after showing what they may do ([tutorial](examples/plugins/chapter-skipper/README.md), [specification](docs/plugin-system-spec.md)).
- **CPM.cmake Package Management**: Integrated CMake Package Manager (CPM) for zero-setup, reproducible dependency resolution and caching with zero external CLI requirements.
- **Standard Tooling**: Clang-Format, Clang-Tidy, and CMake Presets for Debug, Release, and Sanitizers.

---

## Project Structure

```
mpvx/
├── CMakeLists.txt            # Main CMake build definition
├── CMakePresets.json         # Build & test presets (see Building and Running)
├── Taskfile.yml              # go-task shortcuts: build, test, install, run
├── taskfiles/android.yml     # Android toolchain, build and device tasks
├── cmake/                    # Dependencies (CPM, libmpv, Slint), Android toolchain files
├── scripts/                  # Dependency setup, UI lint, fuzzing, signing the plugin list, Android helpers
├── include/mpvx/             # Public headers of the core, cloud and plugin libraries
├── sdk/cpp/                  # What mpvx and plugins written in C++ share
├── plugins/gdrive/           # Google Drive: the plugin, and the code it shares with the built-in version
├── examples/plugins/         # Example plugins, with a tutorial
├── src/
│   ├── *.cpp                 # mpvx_core: player, renderer, library, config, keymap, playlists
│   ├── app/                  # UI glue: app_run.cpp and one controller per feature
│   ├── cloud/                # mpvx_cloud: Google Drive accounts, streaming, transfers
│   ├── plugin/               # mpvx_plugin: starts plugins, isolates them, answers their requests
│   └── platform/             # Entry points and platform ports (linux, android)
├── ui/                       # Slint UI: app-window.slint, themes, components
├── android/                  # Gradle project for the Android app
├── tests/                    # Catch2 and headless UI tests, fuzz targets, sanitizer settings
└── docs/                     # Feature specifications
```

---

## Prerequisites

- **C++ Compiler**: GCC 16+ (tested on GCC 16.2.1). mpvx uses C++26 static reflection (`-freflection`), which only GCC implements today.
- **CMake**: Version 3.25 or newer.
- **`libmpv`**:
  - Fedora: `sudo dnf install -y mpv-devel` (or runs automatically via `scripts/setup-deps.sh`).
  - Ubuntu/Debian: `sudo apt-get install -y libmpv-dev`.
  - Arch Linux: `sudo pacman -S mpv`.
- **`libsystemd`** (optional, recommended): provides sd-bus, used to open the desktop's native file picker through the XDG Desktop Portal. Without it, Open File / Open Folder / Load Subtitle only work when `zenity` or `kdialog` is installed.
  - Fedora: `sudo dnf install -y systemd-devel`.
  - Ubuntu/Debian: `sudo apt-get install -y libsystemd-dev`.
  - Arch Linux: included in `systemd-libs`.
- **`libcurl` 8+ and OpenSSL**, with development files: for Google Drive and plugins. Build without them with `-DMPVX_ENABLE_CLOUD=OFF -DMPVX_ENABLE_PLUGINS=OFF`.
- **`libpsl`**, with development files: for plugins.
- **`bubblewrap`** (to run plugins): mpvx starts without it, but then plugins can't be isolated and don't run. The package has this name on Fedora, Ubuntu/Debian and Arch Linux.
  - Ubuntu 24.04 and newer also need a one-time permission. **Settings › Plugins** shows the two commands.

---

## Building and Running

### 1. Configure
Using CMake presets:
```bash
cmake --preset dev-debug
```

### 2. Build
```bash
cmake --build --preset dev-debug -j2
```
Keep the job count low: the generated UI code needs about 1 GB of memory per compiler process.

### 3. Run Unit Tests
```bash
ctest --preset dev-debug
```

Other presets: `dev-release`, `dev-sanitize` (ASan/UBSan), `dev-tsan` (ThreadSanitizer) and
`dev-analyze` (GCC static analyzer). `task --list` shows shortcuts for them.
The sanitizer presets need GCC's runtimes (Fedora: `sudo dnf install libasan libubsan libtsan`).

### 4. Launch Application
```bash
# Launch player
./build/dev-debug/mpvx

# Or open a media file or URL directly:
./build/dev-debug/mpvx "https://commondatastorage.googleapis.com/gtv-videos-bucket/sample/BigBuckBunny.mp4"
```

### 5. Install
```bash
task install                  # release build to ~/.local
task install PREFIX=/opt/mpvx
```
The binary goes to `bin/`. Slint's runtime and the libraries fetched by `scripts/setup-deps.sh` go to
`lib/mpvx/`, so the installed app doesn't depend on this checkout.

### 6. Install on an Android device
```bash
task android:doctor                  # check the toolchain (android:setup, :toolchain and :deps install it)
task android:deploy                  # build the debug APK and install it through adb
task android:deploy SERIAL=<serial>  # when several devices are attached (task android:devices)
```
USB debugging must be enabled on the device. App data is kept. `task android:install` installs the last APK
without rebuilding.

---

## License

This project is licensed under the **GNU General Public License v3.0** (`GPL-3.0-or-later`) — see the [LICENSE](LICENSE) file (or <https://www.gnu.org/licenses/gpl-3.0.html>) for details.
