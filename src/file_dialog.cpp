#include "mpvx/file_dialog.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <random>
#include <span>

#ifdef MPVX_HAVE_PORTAL
#include <systemd/sd-bus.h>
#endif

extern char** environ; // NOLINT(readability-redundant-declaration)

namespace mpvx {

namespace {

constexpr std::array<std::string_view, 9> k_video_extensions{
    "mp4", "mkv", "webm", "mov", "avi", "m4v", "ts", "flv", "wmv"};
constexpr std::array<std::string_view, 8> k_subtitle_extensions{
    "srt", "ass", "ssa", "vtt", "sub", "idx", "sup", "smi"};

[[nodiscard]] FileFilter make_filter(std::string name, std::span<const std::string_view> extensions) {
    FileFilter filter{.name = std::move(name), .globs = {}};
    filter.globs.reserve(extensions.size() * 2);
    // Picker globs are case-sensitive, so list the upper-case spelling as well.
    for (const auto ext : extensions) {
        filter.globs.push_back(std::format("*.{}", ext));
    }
    for (const auto ext : extensions) {
        std::string upper(ext);
        for (auto& c : upper) {
            if (c >= 'a' && c <= 'z') {
                c = static_cast<char>(c - 'a' + 'A');
            }
        }
        filter.globs.push_back(std::format("*.{}", upper));
    }
    return filter;
}

[[nodiscard]] FileFilter all_files_filter() {
    return FileFilter{.name = "All files", .globs = {"*"}};
}

[[nodiscard]] int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

[[nodiscard]] bool has_display() noexcept {
    const char* display = std::getenv("DISPLAY");
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    return (display != nullptr && display[0] != '\0') || (wayland != nullptr && wayland[0] != '\0');
}

// ----------------------------------------------------------------------------
// Helper-tool fallback (zenity, kdialog)
// ----------------------------------------------------------------------------

enum class ToolOutcome : uint8_t { Selected, Cancelled, Missing };

struct ToolResult {
    ToolOutcome outcome = ToolOutcome::Missing;
    std::string path;
};

[[nodiscard]] ToolResult run_dialog_tool(const std::vector<std::string>& args, const std::stop_token& stop) {
    if (args.empty()) {
        return {};
    }
    int out_pipe[2];
    if (pipe2(out_pipe, O_CLOEXEC) != 0) {
        return {};
    }

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& arg : args) {
        argv.push_back(const_cast<char*>(arg.c_str())); // NOLINT(cppcoreguidelines-pro-type-const-cast)
    }
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t pid = -1;
    const int spawn_rc = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(out_pipe[1]);
    if (spawn_rc != 0) {
        close(out_pipe[0]);
        return {};
    }

    std::string output;
    bool stopped = false;
    for (;;) {
        if (stop.stop_requested() && !stopped) {
            stopped = true;
            kill(pid, SIGTERM);
        }
        pollfd pfd{.fd = out_pipe[0], .events = POLLIN, .revents = 0};
        const int ready = poll(&pfd, 1, 100);
        if (ready < 0 && errno != EINTR) {
            break;
        }
        if (ready <= 0) {
            continue;
        }
        char buffer[4096];
        const ssize_t n = read(out_pipe[0], buffer, sizeof(buffer));
        if (n > 0) {
            output.append(buffer, static_cast<size_t>(n));
        } else if (n == 0 || errno != EINTR) {
            break;
        }
    }
    close(out_pipe[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (stopped) {
        return {.outcome = ToolOutcome::Cancelled, .path = {}};
    }
    // 127: the tool is not installed (reported by the child when exec fails).
    if (!WIFEXITED(status) || WEXITSTATUS(status) == 127) {
        return {};
    }
    while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) {
        output.pop_back();
    }
    if (WEXITSTATUS(status) == 0 && !output.empty()) {
        return {.outcome = ToolOutcome::Selected, .path = std::move(output)};
    }
    return {.outcome = ToolOutcome::Cancelled, .path = {}};
}

// ----------------------------------------------------------------------------
// XDG Desktop Portal (org.freedesktop.portal.FileChooser) over sd-bus
// ----------------------------------------------------------------------------

#ifdef MPVX_HAVE_PORTAL

constexpr const char* k_portal_service = "org.freedesktop.portal.Desktop";
constexpr const char* k_portal_object = "/org/freedesktop/portal/desktop";
constexpr const char* k_request_iface = "org.freedesktop.portal.Request";

struct PortalWait {
    bool done = false;
    uint32_t response = 2;
    std::string uri;
};

// Request.Response(u response, a{sv} results); results["uris"] is an array of file URIs.
int on_portal_response(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
    auto* wait = static_cast<PortalWait*>(userdata);
    wait->done = true;
    if (sd_bus_message_read(m, "u", &wait->response) < 0) {
        wait->response = 2;
        return 0;
    }
    if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0) {
        return 0;
    }
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        const char* key = nullptr;
        if (sd_bus_message_read(m, "s", &key) < 0) {
            break;
        }
        if (key != nullptr && std::strcmp(key, "uris") == 0) {
            char** uris = nullptr;
            if (sd_bus_message_enter_container(m, 'v', "as") >= 0) {
                if (sd_bus_message_read_strv(m, &uris) >= 0 && uris != nullptr) {
                    if (uris[0] != nullptr) {
                        wait->uri = uris[0];
                    }
                    for (char** it = uris; *it != nullptr; ++it) {
                        std::free(*it); // NOLINT(cppcoreguidelines-no-malloc)
                    }
                    std::free(uris); // NOLINT(cppcoreguidelines-no-malloc)
                }
                sd_bus_message_exit_container(m);
            }
        } else if (sd_bus_message_skip(m, "v") < 0) {
            break;
        }
        if (sd_bus_message_exit_container(m) < 0) {
            break;
        }
    }
    return 0;
}

[[nodiscard]] int append_filter(sd_bus_message* msg, const FileFilter& filter) {
    int r = sd_bus_message_open_container(msg, 'r', "sa(us)");
    if (r >= 0) {
        r = sd_bus_message_append(msg, "s", filter.name.c_str());
    }
    if (r >= 0) {
        r = sd_bus_message_open_container(msg, 'a', "(us)");
    }
    for (const auto& glob : filter.globs) {
        if (r < 0) {
            break;
        }
        r = sd_bus_message_append(msg, "(us)", static_cast<uint32_t>(0), glob.c_str());
    }
    if (r >= 0) {
        r = sd_bus_message_close_container(msg);
    }
    if (r >= 0) {
        r = sd_bus_message_close_container(msg);
    }
    return r;
}

[[nodiscard]] int append_open_file_args(sd_bus_message* msg, const DialogRequest& request, const std::string& token) {
    // parent_window is empty: Slint exposes no exportable window handle, so the picker is unparented.
    int r = sd_bus_message_append(msg, "ss", "", request.title.c_str());
    if (r >= 0) {
        r = sd_bus_message_open_container(msg, 'a', "{sv}");
    }
    if (r >= 0) {
        r = sd_bus_message_append(msg, "{sv}", "handle_token", "s", token.c_str());
    }
    if (r >= 0) {
        r = sd_bus_message_append(msg, "{sv}", "modal", "b", 1);
    }
    if (r >= 0 && request.directory) {
        r = sd_bus_message_append(msg, "{sv}", "directory", "b", 1);
    }
    if (r >= 0 && !request.start_dir.empty()) {
        // current_folder is a byte string ("ay") that includes its terminating NUL.
        r = sd_bus_message_open_container(msg, 'e', "sv");
        if (r >= 0) {
            r = sd_bus_message_append(msg, "s", "current_folder");
        }
        if (r >= 0) {
            r = sd_bus_message_open_container(msg, 'v', "ay");
        }
        if (r >= 0) {
            r = sd_bus_message_append_array(msg, 'y', request.start_dir.c_str(), request.start_dir.size() + 1);
        }
        for (int i = 0; i < 2 && r >= 0; ++i) {
            r = sd_bus_message_close_container(msg);
        }
    }
    if (r >= 0 && !request.directory && !request.filters.empty()) {
        r = sd_bus_message_open_container(msg, 'e', "sv");
        if (r >= 0) {
            r = sd_bus_message_append(msg, "s", "filters");
        }
        if (r >= 0) {
            r = sd_bus_message_open_container(msg, 'v', "a(sa(us))");
        }
        if (r >= 0) {
            r = sd_bus_message_open_container(msg, 'a', "(sa(us))");
        }
        for (const auto& filter : request.filters) {
            if (r < 0) {
                break;
            }
            r = append_filter(msg, filter);
        }
        for (int i = 0; i < 3 && r >= 0; ++i) {
            r = sd_bus_message_close_container(msg);
        }

        if (r >= 0) {
            r = sd_bus_message_open_container(msg, 'e', "sv");
        }
        if (r >= 0) {
            r = sd_bus_message_append(msg, "s", "current_filter");
        }
        if (r >= 0) {
            r = sd_bus_message_open_container(msg, 'v', "(sa(us))");
        }
        if (r >= 0) {
            r = append_filter(msg, request.filters.front());
        }
        for (int i = 0; i < 2 && r >= 0; ++i) {
            r = sd_bus_message_close_container(msg);
        }
    }
    if (r >= 0) {
        r = sd_bus_message_close_container(msg);
    }
    return r;
}

[[nodiscard]] std::string random_token() {
    std::random_device rd;
    return std::format("mpvx_{:08x}{:08x}", rd(), rd());
}

// nullopt: the portal could not be used at all, so the caller should try the helper tools.
[[nodiscard]] std::optional<DialogResult> run_portal_dialog(const DialogRequest& request, const std::stop_token& stop) {
    sd_bus* bus = nullptr;
    if (sd_bus_open_user(&bus) < 0) {
        return std::nullopt;
    }
    sd_bus_slot* slot = nullptr;
    sd_bus_slot* handle_slot = nullptr;
    sd_bus_message* call = nullptr;
    sd_bus_message* reply = nullptr;
    sd_bus_error error = SD_BUS_ERROR_NULL;
    PortalWait wait;
    std::optional<DialogResult> result;

    const char* unique = nullptr;
    const std::string token = random_token();
    std::string request_path;

    int r = sd_bus_get_unique_name(bus, &unique);
    if (r >= 0) {
        // Subscribe before calling so a fast response cannot be missed.
        request_path = portal_request_path(unique, token);
        r = sd_bus_match_signal(
            bus, &slot, nullptr, request_path.c_str(), k_request_iface, "Response", on_portal_response, &wait);
    }
    if (r >= 0) {
        r = sd_bus_message_new_method_call(
            bus, &call, k_portal_service, k_portal_object, "org.freedesktop.portal.FileChooser", "OpenFile");
    }
    if (r >= 0) {
        r = append_open_file_args(call, request, token);
    }
    if (r >= 0) {
        r = sd_bus_call(bus, call, 0, &error, &reply);
    }
    if (r >= 0) {
        // Portals older than 0.9 pick their own request path; follow whatever was returned.
        const char* handle = nullptr;
        if (sd_bus_message_read(reply, "o", &handle) >= 0 && handle != nullptr && request_path != handle) {
            request_path = handle;
            r = sd_bus_match_signal(
                bus, &handle_slot, nullptr, request_path.c_str(), k_request_iface, "Response", on_portal_response,
                &wait);
        }
    }

    if (r >= 0) {
        // From here on a picker is on screen: never fall back to a second dialog.
        result = DialogResult{.status = DialogStatus::Cancelled, .path = {}};
        while (!wait.done) {
            if (stop.stop_requested()) {
                (void)sd_bus_call_method(
                    bus, k_portal_service, request_path.c_str(), k_request_iface, "Close", nullptr, nullptr, "");
                break;
            }
            const int processed = sd_bus_process(bus, nullptr);
            if (processed < 0) {
                break;
            }
            if (processed == 0 && sd_bus_wait(bus, 100'000) < 0) {
                break;
            }
        }
        if (wait.done && wait.response == 0) {
            if (auto path = file_uri_to_path(wait.uri)) {
                result = DialogResult{.status = DialogStatus::Selected, .path = std::move(*path)};
            }
        }
    }

    sd_bus_error_free(&error);
    sd_bus_message_unref(reply);
    sd_bus_message_unref(call);
    sd_bus_slot_unref(handle_slot);
    sd_bus_slot_unref(slot);
    sd_bus_flush_close_unref(bus);
    return result;
}

#endif // MPVX_HAVE_PORTAL

} // namespace

// ============================================================================
// Pure helpers
// ============================================================================

std::vector<FileFilter> video_file_filters() {
    return {make_filter("Video files", k_video_extensions), all_files_filter()};
}

std::vector<FileFilter> subtitle_file_filters() {
    return {make_filter("Subtitle files", k_subtitle_extensions), all_files_filter()};
}

std::string picker_start_dir_for(std::string_view media_path) {
    if (media_path.empty() || media_path.contains("://")) {
        return {};
    }
    std::error_code ec;
    const auto dir = std::filesystem::absolute(std::filesystem::path(media_path), ec).parent_path();
    if (ec || dir.empty() || !std::filesystem::is_directory(dir, ec) || ec) {
        return {};
    }
    return dir.string();
}

std::optional<std::string> file_uri_to_path(std::string_view uri) {
    constexpr std::string_view scheme = "file://";
    if (!uri.starts_with(scheme)) {
        return std::nullopt;
    }
    uri.remove_prefix(scheme.size());
    const auto slash = uri.find('/');
    if (slash == std::string_view::npos) {
        return std::nullopt;
    }
    const auto host = uri.substr(0, slash);
    if (!host.empty() && host != "localhost") {
        return std::nullopt;
    }
    uri.remove_prefix(slash);

    std::string path;
    path.reserve(uri.size());
    for (size_t i = 0; i < uri.size(); ++i) {
        char c = uri[i];
        if (c == '%') {
            if (i + 2 >= uri.size()) {
                return std::nullopt;
            }
            const int hi = hex_value(uri[i + 1]);
            const int lo = hex_value(uri[i + 2]);
            if (hi < 0 || lo < 0) {
                return std::nullopt;
            }
            c = static_cast<char>((hi << 4) | lo);
            i += 2;
        }
        if (c == '\0') {
            return std::nullopt;
        }
        path.push_back(c);
    }
    return path;
}

std::string portal_request_path(std::string_view unique_name, std::string_view token) {
    if (unique_name.starts_with(':')) {
        unique_name.remove_prefix(1);
    }
    std::string sender(unique_name);
    for (auto& c : sender) {
        if (c == '.') {
            c = '_';
        }
    }
    return std::format("/org/freedesktop/portal/desktop/request/{}/{}", sender, token);
}

std::vector<std::string> zenity_dialog_argv(const DialogRequest& request) {
    std::vector<std::string> argv{"zenity", "--file-selection", std::format("--title={}", request.title)};
    if (!request.start_dir.empty()) {
        argv.push_back(std::format("--filename={}/", request.start_dir)); // trailing slash: a folder, not a file
    }
    if (request.directory) {
        argv.emplace_back("--directory");
        return argv;
    }
    for (const auto& filter : request.filters) {
        std::string spec = std::format("--file-filter={} |", filter.name);
        for (const auto& glob : filter.globs) {
            spec += ' ';
            spec += glob;
        }
        argv.push_back(std::move(spec));
    }
    return argv;
}

std::vector<std::string> kdialog_dialog_argv(const DialogRequest& request) {
    // No filter argument: its syntax differs between kdialog generations.
    return {"kdialog", "--title", request.title, request.directory ? "--getexistingdirectory" : "--getopenfilename",
            request.start_dir.empty() ? std::string(".") : request.start_dir};
}

// ============================================================================
// Entry point
// ============================================================================

DialogResult run_file_dialog_blocking(const DialogRequest& request, std::stop_token stop) {
    if (!has_display()) {
        return {};
    }

#ifdef MPVX_HAVE_PORTAL
    if (auto portal = run_portal_dialog(request, stop)) {
        return std::move(*portal);
    }
#endif

    for (const auto& argv : {zenity_dialog_argv(request), kdialog_dialog_argv(request)}) {
        auto tool = run_dialog_tool(argv, stop);
        switch (tool.outcome) {
            case ToolOutcome::Selected:
                return {.status = DialogStatus::Selected, .path = std::move(tool.path)};
            case ToolOutcome::Cancelled:
                return {.status = DialogStatus::Cancelled, .path = {}};
            case ToolOutcome::Missing:
                break;
        }
    }
    return {};
}

} // namespace mpvx
