#pragma once

// Plugins (docs/plugin-system-spec.md): separate, sandboxed programs that talk JSON-RPC 2.0 with
// mpvx over stdin and stdout. This is all the app sees of them: no glaze or curl types.

#include "mpvx/core.hpp"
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

struct mpv_handle;
namespace mpvx {
class LibrarySource;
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

// A button of a plugin: next to an error message ("Play anyway"), on its page, or on a job.
struct ErrorAction {
    std::string label;
    std::string command;
    Json args;  // an object, or ""
    bool danger{false};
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
    PlaylistsWrite,
    HistoryWrite,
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
enum class BlockReason : uint8_t { None, NoSandbox, MissingRuntime, NotApproved, Incompatible, Revoked, BadPackage, NotReady };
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

// What a plugin shows above its settings (§10.4). All text is plain text.
struct PageRow {
    std::string icon, title, detail, state;  // `icon` may be a name that mpvx doesn't know
    std::optional<double> progress;          // 0 to 1
    std::vector<ErrorAction> actions;
    friend bool operator==(const PageRow&, const PageRow&) = default;
};
struct PageSection {
    std::string title;
    bool steps{false};  // numbered instructions
    std::vector<PageRow> rows;
    friend bool operator==(const PageSection&, const PageSection&) = default;
};

// Something that takes long, in the jobs popover (§10.5).
struct JobPhase {
    std::string label;
    double done{0}, total{0};  // total 0 = unknown
    friend bool operator==(const JobPhase&, const JobPhase&) = default;
};
struct JobView {
    enum class State : std::uint8_t { Queued, Running, Paused, Failed, Done } state{State::Queued};
    std::string plugin, plugin_name;  // the ID and the name
    std::string id, title, detail, unit, message;
    std::vector<JobPhase> phases;
    std::optional<double> eta_s;
    std::vector<ErrorAction> actions;
    friend bool operator==(const JobView&, const JobView&) = default;
};

// A dialog of a plugin, which must show the plugin's name (§10.4).
struct FormField {
    PluginSetting setting;  // Toggle, Choice, Number or Text. For a checklist, only key, label, help, group and options.
    bool checklist{false};
    std::vector<std::string> checked;  // the values of the options that are checked at first
};
struct Prompt {
    enum class Kind : std::uint8_t {
        Confirm,
        Form,
        PickFile,
        PickFolder,  // among the plugin's own, with PluginHost::browse()
        SignIn,      // the browser should be open; there are only Cancel and `link`
    } kind{Kind::Confirm};
    std::uint64_t ticket{0};
    std::string plugin, plugin_name;
    std::string title, text, submit;  // `submit` is the label of the button
    bool danger{false};
    std::vector<FormField> fields;
    std::vector<std::string> extensions;  // PickFile, without the dot; empty = any
    std::string purpose, space;           // PickFolder: library or save; where to begin, or ""
    std::string problem;                  // why the last answer was refused
    std::string link;                     // SignIn: the page, if the browser didn't open
};
struct PromptAnswer {
    bool accepted{false};
    PluginSettings values{};                                    // Form, by key
    std::map<std::string, std::vector<std::string>> checked{};  // Form, the checklists by key
    std::filesystem::path file{};                               // PickFile
    std::string contents{};                                     // of the file; mpvx reads it
    std::string space{}, folder{}, name{};                          // PickFolder
};
struct RemoteFolder {
    std::string space, folder, name, detail;
    bool selectable{true};
};
struct RemoteFolders {
    std::vector<RemoteFolder> folders;
    std::string cursor;  // for more of them; "" = that's all
    bool can_create{false};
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
    std::vector<PageSection> page;
    bool own_page{false};         // it fills `page`, perhaps only once page_opened() has started it
    bool secrets_in_file{false};  // it has passwords, and there is no keyring for them
    std::vector<std::string> sites;  // whose sign-in in the browser it may use
};

// What the user is asked before a plugin is installed, or may run again (§12.2).
struct Consent {
    std::uint64_t ticket{0};  // for approve() and discard()
    std::string id, name, author, version;
    std::string replaces;  // the installed version; "" = a new plugin
    std::string source;    // "owner/repo"
    PluginOrigin origin{PluginOrigin::Index};
    bool old_list{false};  // the list of plugins has expired
    bool other_owner{false};  // what is left of an earlier plugin with this ID isn't for this one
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
    std::vector<CatalogEntry> installed;  // the others. `version` is "": plugins() has it.
};
// What GitHub says about the repository of a plugin on the list (§11.4).
struct RepositoryInfo {
    std::string name, owner, description, language;  // the last two can be ""
    std::uint64_t stars{0}, forks{0}, issues{0};     // GitHub counts pull requests as issues
    std::optional<std::chrono::sys_seconds> updated;  // the last push
    std::filesystem::path avatar;                    // a picture of the owner; "" = none
};

// Where a command was chosen (§5.6). Empty strings are left out.
struct CommandContext {
    std::string source{};  // player, item, link, global, settings, page, job or error
    std::string path{};    // of the video or folder it is about, for `item`, `uri` or `folder`
    bool folder{false};
    std::string job{};  // its ID
    Json args{};        // of the ErrorAction, unchanged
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
struct PlaylistInfo {
    std::string id, name;
    std::size_t count{0};
    bool read_only{false};  // written by a newer mpvx
};
struct PlaylistPlace {  // an entry: both must match
    std::string playlist;
    std::size_t index{0};
    std::string path;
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
// them may block, except watch_info, mark_watched, library, open_media and playlist_*, which are called on worker threads.
// An `answer` is called exactly once, on any thread. Paths can be addresses.
struct AppBridge {
    using Answer = std::function<void(Result<void>)>;
    std::function<MediaState()> media;
    std::function<void(bool paused)> set_paused;
    std::function<void()> stop;
    std::function<void(int by, Answer answer)> step;  // 1 = next in the queue, -1 = previous; also if nothing is open
    std::function<void(double seconds, bool exact)> seek;
    std::function<void(double volume)> set_volume;
    std::function<void(bool muted)> set_muted;
    std::function<void(double speed)> set_speed;
    std::function<LoopMode()> loop;
    std::function<void(LoopMode mode)> set_loop;
    std::function<void(bool on, Answer answer)> set_fullscreen;  // on: the player comes to the front too
    std::function<void(std::string_view type, std::optional<int> id)> set_track;  // MediaTrack::type; nullopt = off
    std::function<void(std::string path, std::string title)> open;  // the title may be ""
    std::function<YtdlData()> ytdl;
    std::function<void(std::function<void(QueueView)> answer)> queue;
    std::function<void(std::string path, std::string title, bool next, Answer answer)> queue_add;
    std::function<void(std::size_t index, std::string path, Answer answer)> queue_remove;  // both must match
    std::function<void(Answer answer)> queue_clear;
    // Plays an entry and keeps the queue. Both must match. No index: the current entry, whatever its path.
    std::function<void(std::optional<std::size_t> index, std::string path, Answer answer)> queue_play;
    std::function<std::vector<PlaylistInfo>()> playlists;  // the last changed first
    std::function<void(PlaylistInfo playlist, std::vector<QueueEntry> entries, std::size_t start, Answer answer)> play_playlist;
    // Changes to playlists, as the user makes them. Nothing changes if one fails.
    std::function<Result<std::string>(const std::string& name)> playlist_create;                                      // returns its ID
    std::function<Result<std::size_t>(const std::string& id, const std::vector<QueueEntry>& entries)> playlist_add;  // at the end; returns how many
    std::function<Result<void>(const PlaylistPlace& entry)> playlist_remove;
    std::function<Result<void>(const PlaylistPlace& entry, std::size_t to)> playlist_move;
    std::function<Result<void>(const std::string& id, const std::string& name)> playlist_rename;
    std::function<Result<void>(const std::string& id, const std::string& plugin)> playlist_delete;  // the plugin's name, for the message
    std::function<Result<void>(const std::string& id)> playlist_restore;
    std::function<WatchInfo(const std::string& path)> watch_info;
    std::function<void(const std::string& path, bool watched)> mark_watched;  // either way, forgets the position
    std::function<LibraryPage(const LibraryQuery&)> library;
    std::function<Result<std::shared_ptr<RangeReader>>(const std::string& path)> open_media;  // to read the open file
    std::function<void(NewSubtitles)> add_subtitles;                                          // to the open file
    // The user's library folders, on any thread. mpvx keeps at most kMaxLibraryRoots.
    std::function<std::vector<std::string>()> library_roots;
    std::function<void(std::vector<std::string> add, std::vector<std::string> remove)> change_library_roots;
    std::function<void()> sources_changed;  // the names, states or videos in folders of plugins; any thread, often
    std::function<void()> schemes_added;    // make_source() knows more addresses than before; any thread
    std::function<bool()> metered;          // the connection costs money; any thread, may block
    std::function<void(std::string url)> open_url;  // in the browser
    std::function<void(PluginNotice)> notice;
    std::function<void(std::string title, std::string body)> notify;  // on the desktop, or as a notice while the window has the focus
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

// A plugin that is part of this program (§13.5). It has a thread of its own, but no isolation.
struct LinkedPlugin {
    std::string manifest;  // the text of its mpvx-plugin.json
    // Gets one end of a socket pair, which it closes. Returns soon after mpvx has closed the other.
    std::function<int(int socket)> run;
};

// What the user chose under [browser_sign_in] (§10.9).
struct BrowserSignIn {
    std::string browser{};             // yt-dlp's name for it, such as "firefox"; "" = none
    std::string name{};                // for the user
    std::filesystem::path profile{};   // "" = the one that yt-dlp finds
    bool needs_profile{false};         // yt-dlp can't find it, so an empty `profile` is an error
    std::string ytdlp{};               // the program; "" = from PATH
    friend bool operator==(const BrowserSignIn&, const BrowserSignIn&) = default;
};

struct HostOptions {
    // Each is ".../mpvx".
    std::filesystem::path config_dir, state_dir, cache_dir, data_dir, runtime_dir;
    std::filesystem::path bundled_dir;  // the plugins installed with mpvx, one folder each
    std::vector<LinkedPlugin> linked;
    std::filesystem::path bwrap{"/usr/bin/bwrap"};
    std::filesystem::path launcher;       // mpvx-plugin-launch
    std::map<std::string, bool> enabled;  // the switches in config.toml
    std::map<std::string, PluginSettings> settings;  // the rest of the plugins' tables there
    BrowserSignIn browser;
    bool check_updates{true};                        // once a day, if the user installed any plugin
    Fetch fetch;                                     // for tests, in place of the internet
    std::vector<PublicKey> index_keys;               // for tests, in place of the ones compiled in
    std::optional<DevPlugin> dev;
    std::function<void(std::string_view line)> trace;  // gets the messages of `dev`, without secrets; on T9
    double time_scale{1.0};                            // for tests: multiplies every deadline and delay
    bool allow_loopback_http{false};                   // for tests: http://127.0.0.1:<port> can be a video (§8.2)
    bool secrets_in_file{false};                       // for tests: never use the keyring
};

// A library folder of a plugin, for the sidebar and the banner over the library (§9.1, §12.3).
struct LibraryFolderView {
    enum class State : std::uint8_t { Ready, Connecting, Offline, NeedsSignIn, Missing } state{State::Missing};
    std::string plugin, plugin_name;  // the ID and the name
    std::string name, detail, message;
    std::optional<ErrorAction> action;  // of the plugin
    enum class Fix : std::uint8_t { None, TurnOn, Install, ShowPlugin } fix{Fix::None};  // of mpvx
    friend bool operator==(const LibraryFolderView&, const LibraryFolderView&) = default;
};
struct OpenedLink {
    std::string uri, name;
    bool is_folder{false};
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
    virtual void set_browser(BrowserSignIn browser) = 0;
    virtual void forget_site(std::string_view id, std::string_view site) = 0;  // one of PluginView::sites
    // Its page in Settings was opened, which some plugins start for.
    virtual void page_opened(std::string_view id) = 0;
    using Answer = AppBridge::Answer;
    virtual void run_command(std::string_view id, std::string command, CommandContext context, Answer answer) = 0;

    // --- Installing (§11.4). Answers come on T9, exactly once ---
    [[nodiscard]] virtual Catalog catalog() const = 0;
    virtual void refresh_catalog() = 0;  // when the Plugins page is opened
    // "owner/repo" of a plugin on the list. From GitHub if mpvx hasn't asked for a day. A newer question
    // cancels one that hasn't begun: only one plugin's details are open.
    using RepositoryAnswer = std::function<void(Result<RepositoryInfo>)>;
    virtual void repository_info(std::string_view repo, RepositoryAnswer answer) = 0;
    // nullopt: there was nothing to ask, and it is installed.
    using ConsentAnswer = std::function<void(Result<std::optional<Consent>>)>;
    virtual void install(std::string_view id, ConsentAnswer answer) = 0;           // from the list; also an update
    virtual void install_unlisted(std::string_view repo, ConsentAnswer answer) = 0;  // "owner/repo"
    virtual void review(std::string_view id, ConsentAnswer answer) = 0;             // one that is NotApproved
    virtual void approve(std::uint64_t ticket, Answer answer) = 0;
    virtual void discard(std::uint64_t ticket) = 0;
    virtual void remove(std::string_view id, bool with_data) = 0;

    // --- What plugins show (§10.4, §10.5). set_on_changed() tells when it changed; any thread ---
    [[nodiscard]] virtual std::vector<Prompt> prompts() const = 0;  // open dialogs, the oldest first
    // Closes the dialog, unless the answer can't be used: then its `problem` says why.
    virtual void answer_prompt(std::uint64_t ticket, PromptAnswer answer) = 0;
    // For a PickFolder dialog. `space` and `folder` "": the places to begin.
    using FoldersAnswer = std::function<void(Result<RemoteFolders>)>;
    virtual void browse(std::uint64_t ticket, std::string space, std::string folder, std::string cursor, FoldersAnswer answer) = 0;
    using FolderAnswer = std::function<void(Result<RemoteFolder>)>;
    virtual void create_folder(std::uint64_t ticket, std::string space, std::string parent, std::string name, FolderAnswer answer) = 0;
    [[nodiscard]] virtual std::vector<JobView> jobs() const = 0;

    // --- Videos from plugins (§8, §9) ---
    // The host must outlive every mpv handle and LibrarySource that it was used for.
    // Right after mpv_initialize(). The player's handle also gets the schemes of plugins that are
    // installed later, so it must stay until begin_shutdown().
    [[nodiscard]] virtual Result<void> register_schemes(mpv_handle* handle, bool is_player) = 0;
    // nullptr if it isn't a library folder of a plugin. Never blocks; any thread.
    [[nodiscard]] virtual std::shared_ptr<LibrarySource> make_source(std::string_view root_uri) = 0;
    [[nodiscard]] virtual LibraryFolderView library_folder(std::string_view root_uri) const = 0;
    // The window has the focus again, or the user `asked` for it.
    virtual void sync_library(bool asked) = 0;
    // Why the player couldn't open this address, or couldn't go on reading it. To mpv, the second is the
    // end of the file. Forgotten when it is opened again, or once it can be read again. Any thread.
    [[nodiscard]] virtual std::optional<Error> last_stream_error(std::string_view uri) const = 0;
    using SubtitlesAnswer = std::function<void(std::vector<std::string> uris)>;  // on another thread
    virtual void find_subtitles(std::string_view uri, SubtitlesAnswer answer) = 0;  // next to a video of a plugin
    using LinkAnswer = std::function<void(Result<OpenedLink>)>;                    // on another thread
    virtual void open_link(std::string_view url, LinkAnswer answer) = 0;  // NotFound: no plugin plays such links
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
