#pragma once

// Runs the plugins (docs/plugin-system-spec.md §3, §6). Everything with a trailing underscore
// belongs to T9 unless it says otherwise.

#include "mpvx/plugin.hpp"
#include "plugin/api.hpp"
#include "plugin/dialogs.hpp"
#include "plugin/instance.hpp"
#include "plugin/isolation.hpp"
#include "plugin/item_ids.hpp"
#include "plugin/jobs.hpp"
#include "plugin/legacy_drive.hpp"
#include "plugin/loop.hpp"
#include "plugin/manifest.hpp"
#include "plugin/packages.hpp"
#include "plugin/player_watch.hpp"
#include "plugin/process.hpp"
#include "plugin/registry.hpp"
#include "plugin/remote_hub.hpp"
#include "plugin/remote_sync.hpp"
#include "plugin/cookies.hpp"
#include "plugin/secrets.hpp"
#include "plugin/settings.hpp"
#include "plugin/sign_in.hpp"
#include "plugin/supervisor.hpp"
#include "sdk/channel.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <condition_variable>
#include <deque>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::plugin {

inline constexpr int kProtocol = 1;
inline constexpr std::size_t kMaxLogLines = 500;
inline constexpr std::chrono::milliseconds kChangedInterval{250};  // for the log, pages and jobs
[[nodiscard]] inline Error closing() { return fail(ErrorCode::Unavailable, "mpvx is closing").error(); }

class Host final : public PluginHost {
public:
    Host(HostOptions options, AppBridge app);
    ~Host() override;
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    void app_ready() override;
    void media_changed() override;
    void library_changed() override;
    void begin_shutdown() override;
    void shutdown() override;
    [[nodiscard]] std::vector<PluginView> plugins() const override;
    [[nodiscard]] std::vector<std::string> notes() const override;
    [[nodiscard]] std::vector<std::string> log(std::string_view id) const override;
    void set_on_changed(std::function<void()> fn) override;
    void set_enabled(std::string_view id, bool on) override;
    void restart(std::string_view id) override;
    void set_settings(std::string_view id, PluginSettings values) override;
    void allow_without_isolation(std::string_view id, bool allow) override;
    void set_browser(BrowserSignIn browser) override;
    void forget_site(std::string_view id, std::string_view site) override;
    void page_opened(std::string_view id) override;
    void run_command(std::string_view id, std::string command, CommandContext context, Answer answer) override;
    [[nodiscard]] Catalog catalog() const override;
    void refresh_catalog() override;
    void repository_info(std::string_view repo, RepositoryAnswer answer) override;
    void install(std::string_view id, ConsentAnswer answer) override;
    void install_unlisted(std::string_view repo, ConsentAnswer answer) override;
    void review(std::string_view id, ConsentAnswer answer) override;
    void approve(std::uint64_t ticket, Answer answer) override;
    void discard(std::uint64_t ticket) override;
    void remove(std::string_view id, bool with_data) override;
    [[nodiscard]] std::vector<Prompt> prompts() const override;
    void answer_prompt(std::uint64_t ticket, PromptAnswer answer) override;
    void browse(std::uint64_t ticket, std::string space, std::string folder, std::string cursor, FoldersAnswer answer) override;
    void create_folder(std::uint64_t ticket, std::string space, std::string parent, std::string name, FolderAnswer answer) override;
    [[nodiscard]] std::vector<JobView> jobs() const override;
    [[nodiscard]] Result<void> register_schemes(mpv_handle* handle, bool is_player) override;
    [[nodiscard]] std::shared_ptr<LibrarySource> make_source(std::string_view root_uri) override;
    [[nodiscard]] LibraryFolderView library_folder(std::string_view root_uri) const override;
    void sync_library(bool asked) override;
    [[nodiscard]] std::optional<Error> last_stream_error(std::string_view uri) const override;
    void find_subtitles(std::string_view uri, SubtitlesAnswer answer) override;
    void open_link(std::string_view url, LinkAnswer answer) override;

    // What the plugin did wrong so far, for --plugin-check. Any thread.
    [[nodiscard]] std::vector<std::string> problems(std::string_view id) const;
    // For --plugin-exec: how to run a plugin with these arguments, or why it can't run. Waits for
    // the checks. This Host mustn't be running anything, and must stay alive while the plugin runs.
    [[nodiscard]] std::expected<ProcessSpec, std::string> prepare(const std::string& id, std::vector<std::string> args);

private:
    using Ms = std::chrono::milliseconds;
    using OnReply = std::function<void(Result<Json>)>;

    struct Session;
    struct Run;
    // What happens to a plugin as soon as nothing of it runs any more.
    struct Change {
        bool remove{false}, with_data{false};
        std::filesystem::path folder;  // the version to use from now on
        PluginOrigin origin{PluginOrigin::Index};
        bool start{false};
    };
    struct Command {
        std::string command;
        CommandContext context;
        Answer answer;
        std::string item;  // the ID of context.path
    };
    struct Waiting {  // for a plugin that is starting. One of them is called.
        std::function<void(Run&)> send;
        std::function<void(const std::string& why)> drop;  // it won't run
        std::function<void()> late{};
        Loop::TimerId timer{0};  // for `late`
    };
    // From another thread, which waits for the answer.
    struct Question {
        std::string method;
        Json params;
        Loop::Time until;
        std::mutex mutex;
        std::condition_variable cv;
        std::optional<RemoteProvider::Reply> reply;  // under mutex
        std::atomic<bool> dropped{false};            // nobody waits any more
        std::weak_ptr<Run> run;                      // T9: who was asked
        std::int64_t request{0};                     // T9
        void answer(RemoteProvider::Reply r);
    };
    // One process, from its start to its end. After a fault it stays until the process is gone.
    struct Run {
        Session* session{nullptr};
        std::shared_ptr<const Manifest> manifest;  // it was started with this one; a developer can break the session's meanwhile
        std::optional<InUse> in_use;               // of an installed version
        std::unique_ptr<Process> process;
        std::unique_ptr<Channel> channel;
        bool ready{false};
        bool over{false};    // ignore everything but its exit
        bool killed{false};  // by mpvx
        std::array<std::string, 3> paths;  // state, cache and run, as the plugin sees them
        std::vector<std::string> folders;  // the user's library folders of this plugin, as it knows them
        Json settings;                     // the same for its settings
        std::set<PlayerEvent> events;
        std::map<int, std::int64_t> commands;  // command.run requests without an answer, by their number here
        int last_command{0};
        // As long as one is open, the plugin may ask the user something (§10.4): until this time, which every
        // answer moves. nullopt: the user has closed its dialogs and wants to be left alone.
        std::optional<Loop::Time> user_waits_until;
        int closed_dialogs{0};  // one after the other
        bool wants_library{false}, wants_ping{false};
        bool uncounted{false};  // the reply being sent has its own limit
        Loop::Time heard;  // when it last sent something
        std::string log_part;
        LineSplitter trace_lines;
        Loop::TimerId tick{0}, ping{0}, step{0};
    };
    struct Session {
        std::string id;
        PluginOrigin origin{PluginOrigin::Bundled};
        std::filesystem::path folder;
        std::function<int(int)> linked;    // instead of a program, see LinkedPlugin
        std::optional<Manifest> manifest;  // nullopt: the package is broken
        Supervisor supervisor{false};
        BlockReason reason{BlockReason::None};
        std::string message, commands;
        BlockReason defect{BlockReason::None};  // of the package itself; explained by defect_text
        std::string defect_text;
        bool allowed_without{false};  // to run without isolation
        bool isolated{true};
        bool checking{false};
        std::uint64_t generation{0};  // counts versions, for checks that end after a change
        bool trial{false};            // see PluginRecord
        std::string offer;            // a newer version
        PluginSettings values;        // from config.toml
        PluginSettingsState settings;
        std::vector<Waiting> waiting;
        std::shared_ptr<Usage> usage{std::make_shared<Usage>()};
        std::function<void(std::string problem)> prepared;  // instead of starting it
        std::optional<Change> change;
        std::shared_ptr<Run> run;
        Loop::TimerId backoff{0};
    };
    struct Ticket {
        Candidate candidate;
        bool installed{false};  // it is in its place already and only needs approval
    };
    struct CheckResult {
        std::string runtime_problem;
        std::optional<IsolationProblem> isolation;
    };
    // Outlives the host.
    struct Gate {
        std::mutex mutex;
        Host* host{nullptr};
    };
    struct Published {
        PluginView view;
        std::deque<std::string> log;
        std::vector<std::string> problems;
        std::vector<PageSection> page;
    };

    // Any thread
    [[nodiscard]] Ms scaled(Ms t) const { return std::chrono::duration_cast<Ms>(t * options_.time_scale); }
    void post_to(std::string_view id, std::function<void(Session&)> fn);
    // Runs `fn` with app_ unless the app is closing.
    bool with_app(const std::function<void()>& fn);

    // Loading
    void load();
    Session* add(std::filesystem::path folder, PluginOrigin origin);
    Session* add(std::unique_ptr<Session> s, const std::expected<Manifest, ManifestError>& m);
    void add_installed(const std::string& id);
    [[nodiscard]] std::filesystem::path bundled_folder(std::string_view id) const;
    [[nodiscard]] PluginRecord record(std::string_view id) const;
    void reload(Session& s);
    void use_manifest(Session& s, const std::expected<Manifest, ManifestError>& m);
    void save(std::function<void(PluginsFile&)> change);

    // Starting
    [[nodiscard]] bool wanted(const Session& s) const;
    void activate_wanted();
    void check(Session& s, Event then);
    void checked(Session& s, Event then, const CheckResult& r);
    // §13.3
    [[nodiscard]] bool must_take_over_drive(const Session& s) const;
    void take_over_drive(Session& s, Event then);
    void drive_taken_over(const std::string& id, std::uint64_t generation, Event then, bool unfinished, const std::expected<void, std::string>& r);
    void block(Session& s, BlockReason reason, std::string message, std::string commands = {});
    void apply(Session& s, Event e);
    [[nodiscard]] std::expected<SandboxSpec, std::string> sandbox_spec(const Session& s) const;
    [[nodiscard]] ProcessSpec process_spec(const Session& s, SandboxSpec sandbox, std::vector<std::string> args = {}) const;
    void spawn(Session& s);
    void open_channel(const std::shared_ptr<Run>& run);
    void initialize(Run& run);
    void initialized(Run& run, const Json& result);
    void subscribe(Run& run, const std::vector<std::string>& events);
    // Installing: worker threads do what takes time
    void check_index(bool asked);
    void index_checked(const Installed<Index>& r, const std::map<std::string, std::string>& releases);
    void use_index(Index index);
    [[nodiscard]] std::string offer_for(const Session& s) const;
    [[nodiscard]] bool revoked(const Session& s) const;
    [[nodiscard]] static std::string revoked_text(const Session& s);
    void ask_consent(Installed<Candidate> c, const ConsentAnswer& answer);
    [[nodiscard]] std::string conflict(const Candidate& c) const;
    [[nodiscard]] Consent consent_for(std::uint64_t ticket, const Candidate& c, const std::vector<std::string>& approved) const;
    void commit(Candidate c, Answer answer);
    void put(Candidate c, Answer answer);
    void committed(const Candidate& c, const std::filesystem::path& folder);
    void change(Session& s, Change c);
    [[nodiscard]] bool same_owner(const Candidate& c) const;
    void update_offer(Session& s);
    void continue_changes();
    void replace_version(Session& s, const Change& c);
    void erase(const std::string& id, bool with_data);
    void restore_bundled(const std::string& id);
    void proved(Session& s);     // the new version has started
    void roll_back(Session& s);  // it didn't
    // Settings and commands
    void evaluate(Session& s);
    void begin_command(const std::string& id, const Command& c);
    void send_command(Run& run, const Command& c);
    [[nodiscard]] bool user_waits(const Run& run) const;
    void user_answered(const std::string& plugin, bool accepted);
    // Sends it now, or as soon as the plugin runs. Starts the plugin if necessary.
    void send_or_wait(Session& s, Waiting w, std::optional<Loop::Time> until = std::nullopt);
    void drop_waiting(Session& s, const std::string& why);
    // Videos (§8, §9)
    [[nodiscard]] RemoteProvider::Reply ask_and_wait(const std::string& id, std::string method, Json params, Ms deadline, const std::atomic<bool>* cancel);
    void begin_question(const std::string& id, const std::shared_ptr<Question>& q);
    void ask_provider(const std::string& id, std::string method, Json params, Ms deadline, OnReply reply);  // starts it if necessary
    [[nodiscard]] BrowserSignIn browser_for(const std::string& id) const;
    void needed(const std::string& id);
    [[nodiscard]] std::vector<std::string> folders_of(const Session& s);
    void tell_folders(Run& run);  // if the user has others now
    void tell_settings(Run& run);  // the same
    void set_presence(const Session& s);
    // Dialogs, pages and jobs (§10.4, §10.5)
    void ask_folders(std::uint64_t ticket, std::string method, Json params, OnReply reply);
    void set_page(const std::string& id, std::vector<PageSection> page);
    void changed_soon();
    // T10
    void begin_check();
    [[nodiscard]] std::string python_problem(std::string_view needed);
    void find_notes();

    // Running
    void on_request(const std::shared_ptr<Run>& run, Request r);
    void on_notification(const std::shared_ptr<Run>& run, Notification n);
    void run_method(const std::shared_ptr<Run>& run, std::string_view method, Json params, std::optional<RequestId> request, OnReply reply);
    void read_output(Run& run, std::string_view bytes);
    std::int64_t ask(Run& run, std::string method, Json params, OnReply reply, std::optional<Ms> deadline);  // gives its ID
    void arm_tick(Run& run);
    void arm_ping(Run& run);
    void refresh_player();
    void broadcast(const std::vector<PlayerWatch::Out>& events);
    void send_event(Run& run, const PlayerWatch::Out& event);
    void send_library_changed();

    // Ending
    void begin_stop(const std::shared_ptr<Run>& run);
    void close_input(Run& run);
    void output_ended(Run& run);
    void fault(Run& run, std::string reason);
    void exited(Run& run, int code, int signal);
    void retire(Session& s);  // forgets s.run; the process may still have to end
    void finish_if_idle();

    // Telling the app
    void say(const Session& s, std::string_view line);     // into the log
    void problem(const Session& s, std::string_view text);  // the same, and a problem for --plugin-check
    void read_log(Run& run, std::string_view bytes);
    void trace(const Run& run, std::string_view arrow, std::string_view line) const;
    void publish(const Session& s);
    void changed();

    const HostOptions options_;
    const Registry registry_;
    std::string python_{"/usr/bin/python3"};

    // Guards app_ against begin_shutdown(): the player is destroyed after it.
    std::mutex app_mutex_;
    AppBridge app_;
    bool app_gone_{false};  // under app_mutex_
    std::atomic<bool> quitting_{false};
    std::atomic<bool> media_dirty_{false}, library_dirty_{false};
    std::shared_ptr<Gate> gate_;  // for answers from the app that come late

    mutable std::mutex views_mutex_;
    std::map<std::string, Published, std::less<>> published_;  // under views_mutex_
    std::vector<std::string> notes_;                           // under views_mutex_
    Catalog catalog_;                                          // under views_mutex_
    std::mutex on_changed_mutex_;
    std::function<void()> on_changed_;  // under on_changed_mutex_

    std::mutex done_mutex_;
    std::condition_variable done_;
    bool all_ended_{false};  // under done_mutex_
    bool shut_down_{false};  // the thread that calls shutdown()

    PluginsFile file_;
    // The plugins' tables in config.toml. Also of plugins that aren't installed: they count once they are.
    std::map<std::string, bool> switches_{options_.enabled};
    std::map<std::string, PluginSettings> values_{options_.settings};
    std::map<std::string, std::unique_ptr<Session>, std::less<>> sessions_;
    std::vector<std::shared_ptr<Run>> ending_;
    std::unique_ptr<Instance> instance_;
    std::unique_ptr<ItemIds> items_;
    PlayerWatch watch_;
    std::unique_ptr<MediaAccess> media_;
    std::unique_ptr<RemoteHub> hub_;    // any thread; there as long as the host
    std::unique_ptr<RemoteSync> sync_;  // T9
    std::set<std::string, std::less<>> needed_;  // plugins whose library folders the user has
    Dialogs dialogs_{[this] { changed(); }};
    Jobs jobs_;
    std::unique_ptr<SignIn> sign_in_;
    std::unique_ptr<Secrets> secrets_;  // its thread must end before loop_
    std::atomic<Secrets*> secrets_ready_{nullptr};  // the same, for other threads
    BrowserSignIn browser_{options_.browser};
    bool secrets_in_file_{false};
    std::unique_ptr<ApiContext> api_;
    std::uint64_t media_load_{0};
    std::optional<Loop::Time> library_sent_;
    Loop::TimerId library_soon_{0};
    Loop::TimerId clock_{0};
    Loop::TimerId changed_soon_{0};
    Loop::TimerId check_timer_{0};
    bool app_ready_{false};
    bool file_opened_{false};

    // The checks before a plugin starts, on T10. Their results are kept for this launch, or until the
    // user restarts a plugin if something was missing.
    std::optional<std::string> python_version_;
    std::optional<std::optional<IsolationProblem>> isolation_;
    bool notes_found_{false};
    std::uint64_t checks_{0};
    std::atomic<std::uint64_t> check_running_{0};  // its number; 0 = none
    std::atomic<bool> cancel_check_{false};

    std::optional<Index> index_;
    bool checking_index_{false};
    std::optional<Loop::Time> index_checked_;
    std::atomic<std::uint64_t> repository_asked_{0};  // the number of the newest question
    std::map<std::uint64_t, Ticket> tickets_;
    std::uint64_t last_ticket_{0};
    const PluginStore store_;
    Packages packages_;  // only on installs_

    // Last, so that they end first.
    Worker worker_;
    Worker installs_;  // downloads take long, and mustn't keep plugins from starting
    Worker reader_;    // T11: videos and the library, which can be on slow disks and networks
    CookieReader cookies_;
    Loop loop_;
};

} // namespace mpvx::plugin
