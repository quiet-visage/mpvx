#pragma once

// Plugins (docs/plugin-system-spec.md): separate, sandboxed programs that talk JSON-RPC 2.0 with
// mpvx over stdin and stdout. This is all the app sees of them: no glaze or curl types.

#include "mpvx/media_state.hpp"
#include "mpvx/remote_uri.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::plugin {

using Json = std::string;  // one raw JSON value, not yet decoded

// JSON-RPC's codes, and mpvx's own from -32001 (§5.3).
enum class ErrorCode : int {
    ParseError = -32700,
    InvalidRequest = -32600,
    MethodNotFound = -32601,
    InvalidParams = -32602,
    Internal = -32603,
    PermissionDenied = -32001,
    NotFound = -32002,
    Cancelled = -32003,
    NotNow = -32004,
    Stale = -32005,
    Unavailable = -32006,
};

// A button next to an error message ("Play anyway").
struct ErrorAction {
    std::string label;
    std::string command;
    Json args;
    friend bool operator==(const ErrorAction&, const ErrorAction&) = default;
};

struct Error {
    ErrorCode code{ErrorCode::Internal};
    std::string message;                // for the log
    std::string user_message;           // data.user_message, at most 300 characters
    std::string permission;             // data.permission, for PermissionDenied
    std::optional<ErrorAction> action;  // data.action
    friend bool operator==(const Error&, const Error&) = default;
};
template <typename T>
using Result = std::expected<T, Error>;

[[nodiscard]] inline std::unexpected<Error> fail(ErrorCode code, std::string message, std::string user_message = {}) {
    Error e;
    e.code = code;
    e.message = std::move(message);
    e.user_message = std::move(user_message);
    return std::unexpected(std::move(e));
}

enum class Permission : uint8_t {  // §7.2
    PlayerObserve,
    PlayerPaths,
    PlayerControl,
    PlayerOpenUri,
    PlayerYtdl,
    PlayerReadFile,
    PlayerAddSubtitles,
    LibraryRead,
    LibraryProvide,
    Network,
    Secrets,
    SignIn,
    Notifications,
    BrowserCookies,
};
[[nodiscard]] std::optional<Permission> permission_from(std::string_view name) noexcept;  // "player.observe"
[[nodiscard]] std::string_view permission_name(Permission p) noexcept;

enum class PluginState : uint8_t { Stopped, Blocked, Starting, Ready, Backoff, Failed, Stopping };  // §6.1
enum class BlockReason : uint8_t { None, NoSandbox, MissingRuntime, NotApproved, Incompatible, Revoked, BadPackage };
enum class PluginOrigin : uint8_t { Bundled, Index, Unlisted, Development };

struct PluginView {
    std::string id, name, version;
    PluginOrigin origin{PluginOrigin::Bundled};
    bool enabled{false};
    bool isolated{true};
    PluginState state{PluginState::Stopped};
    BlockReason reason{BlockReason::None};
    std::string message;   // the reason and its fix, for Settings
    std::string commands;  // what the user can run once to fix it, with a Copy button
    std::vector<Permission> permissions;
};

struct QueueEntry {
    std::string path;  // or address
    std::string title;
};
struct WatchInfo {
    double duration{0};  // 0 = unknown
    double position{0};  // where watching stopped
    bool watched{false};
};
struct QueueView {
    std::vector<QueueEntry> entries;
    std::optional<std::size_t> current;
};
struct YtdlData {
    std::string json, format;  // "" if yt-dlp didn't open the current file
};
struct PluginNotice {
    std::string id, name, text;
    bool can_restart{false};
};

// What plugins can see and do in the app. PluginHost calls these on its own thread, so none of
// them may block, except watch_info, which is called on a worker thread. An `answer` is called
// exactly once, on any thread. Paths can be addresses.
struct AppBridge {
    using Answer = std::function<void(Result<void>)>;
    std::function<MediaState()> media;
    std::function<void(bool paused)> set_paused;
    std::function<void()> stop;
    std::function<void(int by)> step;  // 1 = next in the queue, -1 = previous
    std::function<void(double seconds, bool exact)> seek;
    std::function<void(double volume)> set_volume;
    std::function<void(bool muted)> set_muted;
    std::function<void(double speed)> set_speed;
    std::function<void(std::string_view type, std::optional<int> id)> set_track;  // MediaTrack::type; nullopt = off
    std::function<void(std::string path)> open;
    std::function<YtdlData()> ytdl;
    std::function<void(std::function<void(QueueView)> answer)> queue;
    std::function<void(std::string path, std::string title, bool next, Answer answer)> queue_add;
    std::function<void(std::size_t index, std::string path, Answer answer)> queue_remove;  // both must match
    std::function<void(Answer answer)> queue_clear;
    std::function<WatchInfo(const std::string& path)> watch_info;
    std::function<void(PluginNotice)> notice;
};

struct DevPlugin {  // --plugin-dev
    std::filesystem::path folder;
    bool isolated{true};
};

struct HostOptions {
    // Each is ".../mpvx".
    std::filesystem::path state_dir, cache_dir, data_dir, runtime_dir;
    std::filesystem::path bundled_dir;  // the plugins installed with mpvx, one folder each
    std::filesystem::path bwrap{"/usr/bin/bwrap"};
    std::filesystem::path launcher;       // mpvx-plugin-launch
    std::map<std::string, bool> enabled;  // the switches in config.toml
    std::optional<DevPlugin> dev;
    std::function<void(std::string_view line)> trace;  // gets the messages of `dev`, without secrets; on T9
    double time_scale{1.0};                            // for tests: multiplies every deadline and delay
};

class PluginHost {
public:
    [[nodiscard]] static std::shared_ptr<PluginHost> create(HostOptions options, AppBridge app);
    virtual ~PluginHost() = default;

    // The window has drawn its first frame. Nothing is started before that.
    virtual void app_ready() = 0;
    // Something in AppBridge::media changed. Cheap; any thread, also mpv's.
    virtual void media_changed() = 0;

    // First step of quitting: pending and new requests fail with Unavailable, so no mpv thread
    // stays blocked, and AppBridge isn't called any more. Call it before the player is destroyed.
    virtual void begin_shutdown() = 0;
    virtual void shutdown() = 0;  // §6.4; returns within 3 s

    [[nodiscard]] virtual std::vector<PluginView> plugins() const = 0;
    [[nodiscard]] virtual std::vector<std::string> notes() const = 0;                   // about this system, for Settings
    [[nodiscard]] virtual std::vector<std::string> log(std::string_view id) const = 0;  // at most 500 lines
    virtual void set_on_changed(std::function<void()> fn) = 0;                          // called on T9
    virtual void set_enabled(std::string_view id, bool on) = 0;
    virtual void restart(std::string_view id) = 0;
};

// --plugin-check: prints every problem and what worked to stderr. The exit code.
[[nodiscard]] int check_plugin(const std::filesystem::path& folder, HostOptions options);

// For the app's start, before it reads its config and history: the schemes that installed plugins
// have declared.
void install_saved_schemes(const std::filesystem::path& state_dir);

} // namespace mpvx::plugin
