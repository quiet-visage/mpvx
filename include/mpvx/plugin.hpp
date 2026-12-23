#pragma once

// Plugins (docs/plugin-system-spec.md): separate, sandboxed programs that talk JSON-RPC 2.0 with
// mpvx over stdin and stdout. This is all the app sees of them: no glaze or curl types.

#include "mpvx/library_query.hpp"
#include "mpvx/media_state.hpp"
#include "mpvx/remote_uri.hpp"

#include <array>
#include <chrono>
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
#include <variant>
#include <vector>

namespace mpvx {
class RangeReader;
}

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

enum class PluginSettingKind : uint8_t { Toggle, Choice, Number, Text, Folder, Executable, Button };

struct PluginSettingOption {
    std::string value;
    std::string label;
};

using PluginSettingValue = std::variant<bool, double, std::string>;
using PluginSettings = std::map<std::string, PluginSettingValue>;  // by key

struct PluginSetting {
    std::string key;
    PluginSettingKind kind{PluginSettingKind::Toggle};
    std::string label, help, group;
    PluginSettingValue fallback;  // the manifest's `default`; "" for Folder, Executable and Button
    std::vector<PluginSettingOption> options;                // Choice
    double min{0}, max{0}, step{0};                          // Number
    std::string placeholder;                                 // Text
    std::size_t max_length{kMaxTextSetting};                 // Text, in bytes
    std::string command;                                     // Button

    static constexpr std::size_t kMaxTextSetting = 4096;     // the TOML reader's limit
};

struct PluginCommand {
    std::string id;
    std::string label;
    std::vector<std::string> contexts;  // player, item, link, global
    std::string shortcut;               // "" = none
};

struct SettingView {
    PluginSetting setting;
    PluginSettingValue value;
    std::string problem;  // why the value in config.toml isn't used
};

struct PermissionLine {  // §7.2
    std::string text;
    bool emphasized{false};
    bool added{false};  // an update asks for it
};

struct PluginView {
    std::string id, name, version, author, description, homepage;
    PluginOrigin origin{PluginOrigin::Bundled};
    std::string source;  // "owner/repo" on GitHub, if it was installed from there
    std::string update;  // the newer version that can be installed; "" = none
    bool removable{false};
    bool can_allow{false};        // the user may let it run without isolation (§7.4)
    bool allowed_without{false};  // and has
    bool enabled{false};
    bool isolated{true};
    PluginState state{PluginState::Stopped};
    BlockReason reason{BlockReason::None};
    std::string message;   // the reason and its fix, for Settings
    std::string commands;  // what the user can run once to fix it, with a Copy button
    std::vector<PermissionLine> permissions;
    std::vector<SettingView> settings;
    std::vector<PluginCommand> actions;
    std::vector<std::string> links;  // opened addresses that its `link` command takes; "*" only at the end
};

// What the user is asked before a plugin is installed, or may run again (§12.2).
struct Consent {
    std::uint64_t ticket{0};  // for approve() and discard()
    std::string id, name, author, version;
    std::string replaces;  // the installed version; "" = a new plugin
    std::string source;    // "owner/repo"
    PluginOrigin origin{PluginOrigin::Index};
    bool old_list{false};  // the list of plugins has expired
    std::vector<PermissionLine> permissions;
};

struct CatalogEntry {
    std::string id, name, description, repo, version;
    bool official{false};
};
struct Catalog {
    bool loading{false};
    std::string problem;                  // why the list isn't there or is old
    std::vector<CatalogEntry> available;  // not installed yet, official ones first
};

// Where a command was chosen (§5.6). Empty strings are left out.
struct CommandContext {
    std::string source;  // player, item, link, global, settings, page, job or error
    std::string path;    // of the video or folder it is about, for `item`, `uri` or `folder`
    bool folder{false};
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
    std::string id, text;  // the text names the plugin
    bool can_restart{false};
};
struct NewSubtitles {
    std::string path, title, language;
    bool select{false};
};

// What plugins can see and do in the app. PluginHost calls these on its own thread, so none of
// them may block, except watch_info, library and open_media, which are called on worker threads.
// An `answer` is called exactly once, on any thread. Paths can be addresses.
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
    std::function<LibraryPage(const LibraryQuery&)> library;
    std::function<Result<std::shared_ptr<RangeReader>>(const std::string& path)> open_media;  // to read the open file
    std::function<void(NewSubtitles)> add_subtitles;                                          // to the open file
    std::function<void(std::string url)> open_url;  // in the browser
    std::function<void(PluginNotice)> notice;
};

struct FetchReply {
    long status{0};  // 0 = the server can't be reached
    std::function<std::string(std::string_view name)> header = [](std::string_view) { return std::string(); };  // lowercase name
};
// GET `url`. A 2xx body goes to `sink`, which returns false to stop. Blocking.
using Fetch = std::function<FetchReply(const std::string& url, std::chrono::milliseconds timeout, const std::function<bool(std::string_view)>& sink)>;
using PublicKey = std::array<std::uint8_t, 32>;  // Ed25519

struct DevPlugin {  // --plugin-dev
    std::filesystem::path folder;
    bool isolated{true};
};

struct HostOptions {
    // Each is ".../mpvx".
    std::filesystem::path config_dir, state_dir, cache_dir, data_dir, runtime_dir;
    std::filesystem::path bundled_dir;  // the plugins installed with mpvx, one folder each
    std::filesystem::path bwrap{"/usr/bin/bwrap"};
    std::filesystem::path launcher;       // mpvx-plugin-launch
    std::map<std::string, bool> enabled;  // the switches in config.toml
    std::map<std::string, PluginSettings> settings;  // the rest of the plugins' tables there
    bool check_updates{true};                        // once a day, if the user installed any plugin
    Fetch fetch;                                     // for tests, in place of the internet
    std::vector<PublicKey> index_keys;               // for tests, in place of the ones compiled in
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
    // Videos or folders were added, removed or synced. Cheap; any thread.
    virtual void library_changed() = 0;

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
    virtual void set_settings(std::string_view id, PluginSettings values) = 0;  // everything in its table
    virtual void allow_without_isolation(std::string_view id, bool allow) = 0;
    // Its page in Settings was opened, which some plugins start for.
    virtual void page_opened(std::string_view id) = 0;
    using Answer = AppBridge::Answer;
    virtual void run_command(std::string_view id, std::string command, CommandContext context, Answer answer) = 0;

    // --- Installing (§11.4). Answers come on T9, exactly once ---
    [[nodiscard]] virtual Catalog catalog() const = 0;
    virtual void refresh_catalog() = 0;  // when the Plugins page is opened
    // nullopt: there was nothing to ask, and it is installed.
    using ConsentAnswer = std::function<void(Result<std::optional<Consent>>)>;
    virtual void install(std::string_view id, ConsentAnswer answer) = 0;           // from the list; also an update
    virtual void install_unlisted(std::string_view repo, ConsentAnswer answer) = 0;  // "owner/repo"
    virtual void review(std::string_view id, ConsentAnswer answer) = 0;             // one that is NotApproved
    virtual void approve(std::uint64_t ticket, Answer answer) = 0;
    virtual void discard(std::uint64_t ticket) = 0;
    virtual void remove(std::string_view id, bool with_data) = 0;
};

// --plugin-check: prints every problem and what worked to stderr. The exit code.
[[nodiscard]] int check_plugin(const std::filesystem::path& folder, HostOptions options);

// --plugin-exec (§14.1): runs an installed plugin with mpvx's own stdin and stdout, and waits for
// it. Its exit code, or 3 with the reason on stderr if it can't run. Call it on the main thread:
// the plugin ends with the thread that started it.
[[nodiscard]] int exec_plugin(const std::string& id, std::vector<std::string> args, HostOptions options);

// For the app's start, before it reads its config and history: the schemes that installed plugins
// have declared.
void install_saved_schemes(const std::filesystem::path& state_dir);

} // namespace mpvx::plugin
