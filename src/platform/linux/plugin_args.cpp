#if defined(__ANDROID__)
#error "src/platform/linux is not compiled for Android"
#endif

#include "platform/linux/plugin_args.hpp"

#include "mpvx/platform/paths.hpp"

#include <cstdlib>
#include <format>
#include <system_error>
#include <utility>

namespace mpvx::platform {

namespace fs = std::filesystem;

std::expected<CommandLine, std::string> parse_command_line(std::span<const char* const> args) {
    CommandLine out;
    std::optional<fs::path> dev;
    bool isolated = true;
    bool have_target = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (!arg.starts_with("--plugin-")) {
            if (!std::exchange(have_target, true)) out.open_target = arg;
            continue;
        }
        if (arg == "--plugin-no-sandbox") {
            isolated = false;
            continue;
        }
        if (arg == "--plugin-exec") {
            // Everything after the ID is the plugin's, whatever it looks like.
            if (i > 0) return std::unexpected("'--plugin-exec' must come first.");
            if (args.size() < 2 || *args[1] == '\0' || *args[1] == '-') return std::unexpected("'--plugin-exec' needs a plugin's ID.");
            out.exec = args[1];
            out.exec_args.assign(args.begin() + 2, args.end());
            return out;
        }
        if (arg != "--plugin-dev" && arg != "--plugin-check") {
            std::string error = std::format("Unknown option '{}'.", arg);
            return std::unexpected(std::move(error));
        }
        if (i + 1 == args.size() || *args[i + 1] == '\0' || std::string_view(args[i + 1]).starts_with("--")) {
            std::string error = std::format("'{}' needs a folder.", arg);
            return std::unexpected(std::move(error));
        }
        std::error_code ec;
        fs::path folder = fs::absolute(args[++i], ec).lexically_normal();
        (arg == "--plugin-dev" ? dev : out.check) = std::move(folder);
    }
    if (dev && out.check) return std::unexpected("'--plugin-dev' and '--plugin-check' can't be used together.");
    if (!isolated && !dev) return std::unexpected("'--plugin-no-sandbox' only works with '--plugin-dev'.");
    if (dev) out.dev = plugin::DevPlugin{std::move(*dev), isolated};
    return out;
}

plugin::HostOptions plugin_host_options(const fs::path& program) {
    plugin::HostOptions options;
    std::error_code ec;
    const fs::path bin = program.parent_path();
    const fs::path lib = bin.parent_path() / "lib/mpvx";
    options.launcher = lib / "mpvx-plugin-launch";
    options.bundled_dir = lib / "plugins";
    if (const fs::path beside = bin / "mpvx-plugin-launch"; fs::exists(beside, ec)) {  // not installed
        options.launcher = beside;
        options.bundled_dir = bin / "plugins";
    }
    const char* const runtime = std::getenv("XDG_RUNTIME_DIR");
    // Never /tmp, where others could prepare the folder.
    options.runtime_dir = runtime && *runtime == '/' ? fs::path(runtime) / "mpvx" : Paths{}.dirs().cache / "run";
    return options;
}

} // namespace mpvx::platform
