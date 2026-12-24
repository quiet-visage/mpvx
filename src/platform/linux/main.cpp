// Linux composition root (docs/android-port-spec.md §3.5): parses the command line, picks the
// Slint backend through the renderer policy and runs the portable app.
#if defined(__ANDROID__)
#error "src/platform/linux is not compiled for Android"
#endif

#include "app/app_run.hpp"
#if MPVX_HAS_PLUGINS
#include "app/plugin_bridge.hpp"
#endif
#include "app/renderer_policy.hpp"
#include "platform/linux/plugin_args.hpp"

#include <csignal>
#include <cstdio>
#include <filesystem>
#include <print>
#include <span>
#include <string_view>
#include <system_error>

int main(int argc, char* argv[]) {
    // Some launchers ignore it, and programs inherit that: then nobody can ask how a child has ended.
    std::signal(SIGCHLD, SIG_DFL);
    // Before the renderer policy, which starts mpvx again with the same arguments after a crash.
    const auto line = mpvx::platform::parse_command_line(std::span(argv, static_cast<std::size_t>(argc)).subspan(argc > 0 ? 1 : 0));
    if (!line) {
        std::print(stderr, "mpvx: {}\n{}", line.error(), mpvx::platform::kPluginUsage);
        return 2;
    }

    mpvx::app::AppPorts ports;
#if MPVX_HAS_PLUGINS
    std::error_code ec;
    ports.plugins = mpvx::platform::plugin_host_options(std::filesystem::read_symlink("/proc/self/exe", ec));
    if (line->check) return mpvx::plugin::check_plugin(*line->check, *ports.plugins);
    if (!line->exec.empty()) {
        const auto& dirs = mpvx::platform::Paths{}.dirs();
        const auto path = dirs.config / "config.toml";
        mpvx::app::use_profile(*ports.plugins, dirs, mpvx::ConfigStore(mpvx::load_config(path), path));
        return mpvx::plugin::exec_plugin(line->exec, line->exec_args, *ports.plugins);
    }
    ports.plugins->dev = line->dev;
    ports.plugins->trace = [](std::string_view text) { std::println(stderr, "[plugin] {}", text); };
#else
    if (line->check || line->dev || !line->exec.empty()) {
        std::println(stderr, "mpvx: This build doesn't support plugins.");
        return 2;
    }
#endif
    // Before any Slint object: select_backend() only works before the first window, and the
    // crash guard re-executes argv after a renderer crash (glass spec §3.2).
    ports.boot_renderer = [argv](const std::filesystem::path& state_path, const mpvx::State& state) {
        return mpvx::app::RendererBoot::start(state_path, state, argv);
    };
    ports.no_picker_hint = "No file picker is available. Install xdg-desktop-portal, zenity or kdialog.";

    mpvx::app::AppArgs args;
    args.open_target = line->open_target;
    return mpvx::app::run(ports, args);
}
