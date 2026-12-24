#pragma once

#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx {

// One entry of the picker's file-type dropdown, e.g. {"Video files", {"*.mkv", "*.mp4"}}.
struct FileFilter {
    std::string name;
    std::vector<std::string> globs;
};

struct DialogRequest {
    std::string title;
    bool directory = false;
    std::string start_dir; // folder the picker opens in; empty = the picker's own default
    std::vector<FileFilter> filters; // ignored in directory mode; the first entry is preselected
};

enum class DialogStatus : uint8_t {
    Selected,    // `path` holds the user's choice
    Cancelled,   // a picker was shown and dismissed
    Unavailable, // no picker could be shown (no portal, no helper tool, no display)
    Busy,        // another picker of mpvx is open. run_file_dialog_blocking() doesn't say this.
};

struct DialogResult {
    DialogStatus status = DialogStatus::Unavailable;
    std::string path;
};

// Shows the operating system's file picker and blocks until it is answered. Call from a worker
// thread. Uses the XDG Desktop Portal (org.freedesktop.portal.FileChooser) when built with
// libsystemd, then falls back to zenity and kdialog. Requesting stop closes the picker and
// returns Cancelled.
[[nodiscard]] DialogResult run_file_dialog_blocking(const DialogRequest& request, std::stop_token stop);

[[nodiscard]] std::vector<FileFilter> video_file_filters();
[[nodiscard]] std::vector<FileFilter> subtitle_file_filters();
[[nodiscard]] bool is_subtitle_file(std::string_view name); // by its extension

// Folder to open a picker in for a file related to `media_path` (e.g. its subtitles): the
// directory holding it. Empty for URLs and for paths whose folder does not exist.
[[nodiscard]] std::string picker_start_dir_for(std::string_view media_path);

// MIME types for a document picker that filters by type instead of by glob (Android's
// ACTION_OPEN_DOCUMENT, docs/android-port-spec.md §6.3), from the request's first filter.
[[nodiscard]] std::vector<std::string> picker_mime_types(const DialogRequest& request);

// --- Pure helpers, exposed for tests ---

// "file:///home/a%20b.mkv" -> "/home/a b.mkv". Only local file URIs are accepted.
[[nodiscard]] std::optional<std::string> file_uri_to_path(std::string_view uri);

// Object path the portal uses for a request made by `unique_name` (":1.42") with `token`.
[[nodiscard]] std::string portal_request_path(std::string_view unique_name, std::string_view token);

[[nodiscard]] std::vector<std::string> zenity_dialog_argv(const DialogRequest& request);
[[nodiscard]] std::vector<std::string> kdialog_dialog_argv(const DialogRequest& request);

} // namespace mpvx
