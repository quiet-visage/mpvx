// Linux composition root (docs/android-port-spec.md §3.5): parses the command line, picks the
// Slint backend through the renderer policy and runs the portable app.
#if defined(__ANDROID__)
#error "src/platform/linux is not compiled for Android"
#endif

#include "app/app_run.hpp"
#include "app/renderer_policy.hpp"

int main(int argc, char* argv[]) {
    mpvx::app::AppPorts ports;
    // Before any Slint object: select_backend() only works before the first window, and the
    // crash guard re-executes argv after a renderer crash (glass spec §3.2).
    ports.boot_renderer = [argv](const std::filesystem::path& state_path, const mpvx::State& state) {
        return mpvx::app::RendererBoot::start(state_path, state, argv);
    };
    ports.no_picker_hint = "No file picker is available. Install xdg-desktop-portal, zenity or kdialog.";

    mpvx::app::AppArgs args;
    if (argc > 1) args.open_target = argv[1];
    return mpvx::app::run(ports, args);
}
