// CloudService implementation (docs/google-drive-spec.md §3–§7). The hub that owns accounts,
// token providers, Drive indexes, the gdrive:// protocol and the transfer queue.
//
// Threads: io_ (2 workers: account checks, index sync, folder listing, saves), the sign-in thread
// (loopback listener + token exchange), stream prefetchers, transfer executors. Public methods
// only post work; T0 never blocks here (§3.2).

#include "cloud/accounts.hpp"
#include "cloud/drive_api.hpp"
#include "cloud/drive_index.hpp"
#include "cloud/drive_source.hpp"
#include "cloud/drive_stream.hpp"
#include "cloud/links.hpp"
#include "cloud/loopback.hpp"
#include "cloud/oauth.hpp"
#include "cloud/recent_cache.hpp"
#include "cloud/secret_store.hpp"
#include "cloud/token_provider.hpp"
#include "cloud/transfer_queue.hpp"
#include "cloud/ytdlp.hpp"
#include "fs_util.hpp"
#include "mpvx/platform/desktop.hpp"

#include <mpv/client.h>
#include <mpv/stream_cb.h>
#include <spawn.h>
#include <sys/wait.h>

#if MPVX_HAVE_SDBUS
#include <systemd/sd-bus.h>
#endif

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>

extern char** environ;

namespace mpvx::cloud {

namespace {

int64_t now_s() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// Worker pool for service tasks. State is shared with the threads, so the pool can be stopped
// from one of its own workers (the last owner of the service released inside a task): that
// worker is detached instead of joining itself, and keeps the state alive until it exits.
class Executor {
public:
    explicit Executor(int n) : st_(std::make_shared<State>()) {
        for (int i = 0; i < n; ++i) threads_.emplace_back([st = st_] { loop(st); });
    }
    ~Executor() { stop(); }
    void post(std::function<void()> fn) {
        {
            std::lock_guard lock(st_->mu);
            if (st_->stopped) return;
            st_->q.push_back(std::move(fn));
        }
        st_->cv.notify_one();
    }
    void stop() {
        {
            std::lock_guard lock(st_->mu);
            st_->stopped = true;
            st_->q.clear();
        }
        st_->cv.notify_all();
        for (auto& t : threads_) {
            if (!t.joinable()) continue;
            if (t.get_id() == std::this_thread::get_id()) {
                t.detach();
            } else {
                t.join();
            }
        }
        threads_.clear();
    }

private:
    struct State {
        std::mutex mu;
        std::condition_variable cv;
        std::deque<std::function<void()>> q;
        bool stopped{false};
    };
    static void loop(std::shared_ptr<State> st) {
        while (true) {
            std::function<void()> fn;
            {
                std::unique_lock lock(st->mu);
                st->cv.wait(lock, [&] { return st->stopped || !st->q.empty(); });
                if (st->stopped) return;
                fn = std::move(st->q.front());
                st->q.pop_front();
            }
            fn();
            fn = nullptr;  // release captures (possibly the service itself) before waiting again
        }
    }
    std::shared_ptr<State> st_;
    std::vector<std::thread> threads_;
};

void spawn_detached(std::vector<std::string> argv) {
    std::vector<char*> a;
    for (auto& s : argv) a.push_back(s.data());
    a.push_back(nullptr);
    pid_t pid = -1;
    if (posix_spawnp(&pid, a[0], nullptr, nullptr, a.data(), environ) == 0 && pid > 0) {
        std::thread([pid] {
            int st = 0;
            waitpid(pid, &st, 0);
        }).detach();
    }
}

// Portal OpenURI (§4.3 step 4), xdg-open as fallback.
void open_uri_default(const std::string& url) {
#if MPVX_HAVE_SDBUS
    sd_bus* bus = nullptr;
    if (sd_bus_open_user(&bus) >= 0) {
        sd_bus_message* m = nullptr;
        sd_bus_message* reply = nullptr;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        bool ok = false;
        if (sd_bus_message_new_method_call(bus, &m, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                           "org.freedesktop.portal.OpenURI", "OpenURI") >= 0 &&
            sd_bus_message_append(m, "ss", "", url.c_str()) >= 0 && sd_bus_message_open_container(m, 'a', "{sv}") >= 0 &&
            sd_bus_message_close_container(m) >= 0) {
            ok = sd_bus_call(bus, m, 5'000'000, &err, &reply) >= 0;
        }
        sd_bus_error_free(&err);
        if (reply) sd_bus_message_unref(reply);
        if (m) sd_bus_message_unref(m);
        sd_bus_flush_close_unref(bus);
        if (ok) return;
    }
#endif
    spawn_detached({"xdg-open", url});
}

struct HandleCtx;

} // namespace

class ServiceImpl final : public CloudService, public std::enable_shared_from_this<ServiceImpl> {
public:
    explicit ServiceImpl(CloudOptions opt) : opt_(std::move(opt)) {
        if (!opt_.open_browser) opt_.open_browser = open_uri_default;
        reg_ = load_registry(opt_.state_dir / "cloud-accounts.json");
        for (auto& a : reg_.accounts) {
            a.state = AccountState::Refreshing;  // checked on io_ below
            find_avatar(a);
        }
        TransferQueue::Deps d;
        d.state_dir = opt_.state_dir;
        d.staging_dir = opt_.cache_dir / "staging";
        d.api_for = [this](const std::string& acct) -> std::shared_ptr<DriveApi> {
            auto c = ctx_for(acct, false);
            return c ? c->api() : nullptr;
        };
        d.account = [this](const std::string& acct) { return account(acct); };
        d.prefs = [this] { return prefs(); };
        d.ensure_mpvx_folder = [this](const std::string& acct) { return ensure_mpvx_folder(acct); };
        d.ytdlp = [this](const std::string&) { return ytdlp_config(); };
        d.have_ffmpeg = [this] { return ffmpeg_.load(); };
        d.on_changed = [this] { notify_changed(); };
        d.on_finished = [this](const TransferView& v) {
            std::function<void(const TransferView&)> cb;
            {
                std::lock_guard lock(cb_mu_);
                cb = on_transfer_finished_;
            }
            if (cb) cb(v);
        };
        d.on_uploaded = [this](const std::string& acct, const std::string& file_id) {
            io_.post([self = shared_from_this(), acct, file_id] {
                self->index_uploaded(acct, file_id);
                self->sync_account(acct);
            });
        };
        d.backoff_scale = opt_.backoff_scale;
        transfers_ = std::make_unique<TransferQueue>(std::move(d));
    }

    ~ServiceImpl() override { shutdown(); }

    void start() {
        io_.post([self = shared_from_this()] { self->startup(); });
    }

    void shutdown() override {
        if (shut_.exchange(true)) return;
        cancel_.store(true);
        signin_cancel_.store(true);
        if (signin_thread_.joinable()) {
            // Released from the sign-in thread itself: it can't join itself.
            if (signin_thread_.get_id() == std::this_thread::get_id()) {
                signin_thread_.detach();
            } else {
                signin_thread_.join();
            }
        }
        transfers_->stop();
        io_.stop();
    }

    // --- Observers ---
    void set_on_changed(std::function<void()> fn) override {
        std::lock_guard lock(cb_mu_);
        on_changed_ = std::move(fn);
    }
    void set_on_library_changed(std::function<void()> fn) override {
        std::lock_guard lock(cb_mu_);
        on_library_changed_ = std::move(fn);
    }
    void set_on_transfer_finished(std::function<void(const TransferView&)> fn) override {
        std::lock_guard lock(cb_mu_);
        on_transfer_finished_ = std::move(fn);
    }
    void set_prefs(CloudPrefs p) override {
        bool reprobe = false;
        {
            std::lock_guard lock(mu_);
            reprobe = p.ytdlp_path != prefs_.ytdlp_path;
            prefs_ = std::move(p);
        }
        if (reprobe) io_.post([self = shared_from_this()] { self->probe_tools(); });
        transfers_->poke();
    }

    // --- Snapshots ---
    std::vector<OAuthClient> clients() const override {
        std::lock_guard lock(mu_);
        return reg_.clients;
    }
    std::vector<Account> accounts() const override {
        std::lock_guard lock(mu_);
        return reg_.accounts;
    }
    std::optional<Account> account(std::string_view id) const override {
        std::lock_guard lock(mu_);
        for (const auto& a : reg_.accounts) {
            if (a.id == id) return a;
        }
        return std::nullopt;
    }
    std::optional<SaveTarget> default_target() const override {
        std::lock_guard lock(mu_);
        return reg_.default_target;
    }
    bool keyring_fallback() const override { return fallback_.load(); }
    bool signing_in() const override { return signing_in_.load(); }
    bool can_save() const override {
        std::lock_guard lock(mu_);
        return std::ranges::any_of(reg_.accounts, [](const Account& a) { return a.state == AccountState::Connected && a.can_write; });
    }
    std::string ytdlp_version() const override {
        std::lock_guard lock(mu_);
        return ytdlp_version_;
    }
    bool ffmpeg_available() const override { return ffmpeg_.load(); }

    // --- Clients ---
    void import_client(std::string json, Callback<std::string> done) override {
        io_.post([self = shared_from_this(), json = std::move(json), done = std::move(done)] {
            auto c = parse_client_secret_json(json);
            if (!c) return finish(done, Result<std::string>(std::unexpected(c.error())));
            finish(done, self->store_client(*c));
        });
    }
    void add_client(std::string client_id, std::string secret, std::string label, Callback<std::string> done) override {
        io_.post([self = shared_from_this(), client_id = std::move(client_id), secret = std::move(secret),
                  label = std::move(label), done = std::move(done)] {
            auto c = validate_manual_client(client_id, secret);
            if (!c) return finish(done, Result<std::string>(std::unexpected(c.error())));
            c->project_id = label;
            finish(done, self->store_client(*c));
        });
    }
    void rename_client(std::string id, std::string label) override {
        change_registry([&](Registry& r) {
            if (auto* c = r.client(id)) c->label = label.substr(0, 120);
        });
        notify_changed();
    }
    void remove_client(std::string id, Callback<void> done) override {
        io_.post([self = shared_from_this(), id = std::move(id), done = std::move(done)] {
            std::string client_id;
            bool used = false;
            self->change_registry([&](Registry& r) {
                used = r.accounts_using(id) > 0;
                const auto* const c = r.client(id);
                if (used || !c) return;
                client_id = c->client_id;
                std::erase_if(r.clients, [&](const OAuthClient& x) { return x.id == id; });
            });
            if (used) return finish(done, Result<void>(fail(ErrorCode::Invalid, "Remove the accounts that use this client first.")));
            if (client_id.empty()) return finish(done, Result<void>());
            if (auto s = self->secrets()) (void)s->erase(kSecretClient, client_id);
            self->notify_changed();
            finish(done, Result<void>());
        });
    }

    // --- Sign-in (§4.3) ---
    void sign_in(std::string client_id, std::optional<std::string> reconnect, ScopeSet scopes, Callback<Account> done) override {
        if (signing_in_.exchange(true)) {
            return finish(done, Result<Account>(fail(ErrorCode::Invalid, "A sign-in is already in progress.")));
        }
        if (signin_thread_.joinable()) signin_thread_.join();
        signin_cancel_.store(false);
        notify_changed();
        signin_thread_ = std::thread([self = shared_from_this(), client_id = std::move(client_id), reconnect = std::move(reconnect),
                                      scopes, done = std::move(done)]() mutable {
            auto r = self->run_sign_in(client_id, reconnect, scopes);
            self->signing_in_.store(false);
            self->notify_changed();
            finish(done, std::move(r));
        });
    }
    void cancel_sign_in() override { signin_cancel_.store(true); }

    void remove_account(std::string acct, Callback<void> done) override {
        {
            std::lock_guard lock(mu_);
            if (auto* a = reg_.account(acct)) a->state = AccountState::Removing;
        }
        notify_changed();
        io_.post([self = shared_from_this(), acct = std::move(acct), done = std::move(done)] {
            self->do_remove_account(acct);
            finish(done, Result<void>());
        });
    }

    void set_default_target(SaveTarget t) override {
        change_registry([&](Registry& r) { r.default_target = std::move(t); });
        notify_changed();
    }

    void ensure_mpvx_folder(std::string acct, Callback<std::string> done) override {
        io_.post([self = shared_from_this(), acct = std::move(acct), done = std::move(done)] {
            auto r = self->ensure_mpvx_folder(acct);
            if (r) self->notify_changed();
            finish(done, std::move(r));
        });
    }

    void mark_library_setup(std::string acct) override {
        change_registry([&](Registry& r) {
            if (auto* a = r.account(acct)) a->library_setup_done = true;
        });
    }

    void refresh(bool force) override {
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard lock(mu_);
            if (!force && now - last_refresh_ < std::chrono::minutes(1)) return;  // focus: at most once a minute
            last_refresh_ = now;
        }
        io_.post([self = shared_from_this()] { self->change_registry({}); });  // the user may come from another window of mpvx
        for (const auto& a : accounts()) {
            // Only the user can fix a sign-in; checking it on a timer could show keyring prompts.
            if (!force && a.state == AccountState::NeedsSignIn) continue;
            post_check_and_sync(a.id);
        }
    }

    void recheck_offline() override {
        for (const auto& a : accounts()) {
            if (a.state == AccountState::Offline) post_check_and_sync(a.id);
        }
    }

    void post_check_and_sync(const std::string& acct) {
        io_.post([self = shared_from_this(), acct] {
            self->check_account(acct);
            self->sync_account(acct);
        });
    }

    // --- Streaming (§5) ---
    void register_gdrive(mpv_handle* handle, bool is_player) override;
    std::optional<Error> last_stream_error(std::string_view uri) const override {
        std::lock_guard lock(stream_mu_);
        if (auto it = stream_errors_.find(std::string(uri)); it != stream_errors_.end()) return it->second;
        return std::nullopt;
    }
    void acknowledge_abuse(std::string_view file_id) override {
        std::lock_guard lock(stream_mu_);
        abuse_ok_.insert(std::string(file_id));
    }
    void resolve_drive_link(std::string url, Callback<CloudUri> done) override;
    void find_sidecar_subtitles(std::string uri, Callback<std::vector<std::string>> done) override;
    int open_stream(char* uri, mpv_stream_cb_info* info, HandleCtx* hc);
    // Of the player only: a picture of the same video that can't be loaded says nothing about playing it.
    void record_stream_error(const std::string& uri, const Error& e) {
        std::lock_guard lock(stream_mu_);
        stream_errors_[uri] = e;
    }
    void forget_stream_error(const std::string& uri) {
        std::lock_guard lock(stream_mu_);
        stream_errors_.erase(uri);
    }

    // --- Library (§6) ---
    std::shared_ptr<LibrarySource> make_source(std::string_view root_uri) override;
    std::pair<std::string, std::string> describe_root(std::string_view root_uri) const override;
    void list_folders(std::string account, std::string parent, Callback<std::vector<FolderEntry>> done) override;
    void list_shared_drives(std::string account, Callback<std::vector<SharedDrive>> done) override;
    void create_folder(std::string account, std::string parent, std::string name, Callback<FolderEntry> done) override;
    std::vector<std::string> accounts_with_file(std::string_view file_id) const override;
    std::string web_view_link(std::string_view uri) const override {
        auto u = parse_cloud_uri(uri);
        if (!u) return {};
        if (u->kind == CloudUriKind::File) return std::format("https://drive.google.com/file/d/{}/view", u->id);
        if (u->kind == CloudUriKind::Folder) return std::format("https://drive.google.com/drive/folders/{}", u->id);
        return "https://drive.google.com/";
    }

    // --- Save (§7) ---
    void check_duplicate(SaveRequest req, Callback<std::optional<DuplicateInfo>> done) override;
    void preview_playlist(std::string url, Callback<std::optional<PlaylistPreview>> done) override;
    void save(SaveRequest req, Callback<std::vector<std::string>> done) override;
    void pause_transfer(std::string id) override { transfers_->pause(id); }
    void resume_transfer(std::string id) override { transfers_->resume(id); }
    void cancel_transfer(std::string id) override { transfers_->cancel(id); }
    void retry_transfer(std::string id) override { transfers_->retry(id); }
    void remove_transfer(std::string id) override { transfers_->remove(id); }
    std::vector<TransferView> transfers() const override { return transfers_->views(); }
    bool transfers_read_only() const override { return transfers_->read_only(); }

private:
    template <typename T>
    static void finish(const Callback<T>& cb, Result<T> r) {
        if (cb) cb(std::move(r));
    }

    std::filesystem::path avatar_file(std::string_view acct) const {
        return opt_.cache_dir / "drive" / std::format("{}.avatar", acct);
    }
    void find_avatar(Account& a) const {
        std::error_code ec;
        const auto file = avatar_file(a.id);
        a.avatar_path = std::filesystem::exists(file, ec) ? file : std::filesystem::path();
    }
    std::filesystem::path index_file(std::string_view acct) const {
        return opt_.cache_dir / "drive" / std::format("{}.index.json", acct);
    }

    CloudPrefs prefs() const {
        std::lock_guard lock(mu_);
        return prefs_;
    }
    YtdlpConfig ytdlp_config() const {
        std::lock_guard lock(mu_);
        YtdlpConfig c;
        c.binary = prefs_.ytdlp_path.empty() ? std::string("yt-dlp") : prefs_.ytdlp_path;
        c.cookies_from_browser = prefs_.cookies_from_browser;
        return c;
    }

    std::shared_ptr<SecretStore> secrets() {
        std::lock_guard lock(secrets_mu_);
        if (!secrets_) {
            bool fb = false;
            secrets_ = open_secret_store(opt_.state_dir, opt_.force_file_secrets, fb);
            fallback_.store(fb);
            if (auto* d = dynamic_cast<DbusSecretStore*>(secrets_.get())) {
                d->on_unlock_prompt = [this](bool waiting) {
                    {
                        std::lock_guard reg_lock(mu_);
                        for (auto& a : reg_.accounts) {
                            if (waiting && a.state != AccountState::Connected) a.status_message = "Unlock your keyring to continue";
                            if (!waiting && a.status_message == "Unlock your keyring to continue") a.status_message.clear();
                        }
                    }
                    notify_changed();
                };
            }
        }
        return secrets_;
    }

    void notify_changed() {
        std::function<void()> cb;
        {
            std::lock_guard lock(cb_mu_);
            cb = on_changed_;
        }
        if (cb) cb();
    }
    void notify_library() {
        std::function<void()> cb;
        {
            std::lock_guard lock(cb_mu_);
            cb = on_library_changed_;
        }
        if (cb) cb();
    }
    // For everything that is saved. Without `edit`: only takes over what other mpvx windows have changed.
    void change_registry(const std::function<void(Registry&)>& edit) {
        const RegistryNews news = registry_file_.change(mu_, reg_, edit);
        if (!news.any) return;
        {
            std::lock_guard lock(mu_);
            for (const std::string& id : news.added) {
                if (auto* a = reg_.account(id)) find_avatar(*a);
            }
        }
        {
            std::lock_guard lock(ctx_mu_);  // their folders in the library keep the context, also when an account comes back
            for (const auto* const ids : {&news.added, &news.removed, &news.renewed}) outdated_.insert(ids->begin(), ids->end());
        }
        notify_changed();
        notify_library();
        for (const auto* const ids : {&news.added, &news.renewed}) {
            for (const std::string& id : *ids) post_check_and_sync(id);
        }
    }

    void set_state(const std::string& acct, AccountState s, std::string message = {}) {
        bool changed = false;
        {
            std::lock_guard lock(mu_);
            if (auto* a = reg_.account(acct); a && a->state != AccountState::Removing) {
                changed = a->state != s || a->status_message != message;
                a->state = s;
                a->status_message = std::move(message);
            }
        }
        if (changed) {
            notify_changed();
            notify_library();
            if (s == AccountState::Connected) transfers_->poke();
        }
    }

    // Maps a failure to the account state machine (§4.5).
    void note_error(const std::string& acct, const Error& e) {
        if (e.code == ErrorCode::NeedsSignIn) {
            set_state(acct, AccountState::NeedsSignIn, "Google asked mpvx to sign in again.");
        } else if (e.code == ErrorCode::InvalidClient) {
            std::string client;
            {
                std::lock_guard lock(mu_);
                if (auto* a = reg_.account(acct)) client = a->client;
            }
            // Every account on that client (§4.4).
            for (const auto& a : accounts()) {
                if (a.client == client) {
                    set_state(a.id, AccountState::NeedsSignIn, "Your OAuth client was deleted or its secret changed.");
                }
            }
        } else if (e.code == ErrorCode::Network || e.code == ErrorCode::Timeout) {
            set_state(acct, AccountState::Offline, "You're offline.");
        } else if (e.code == ErrorCode::Unsupported) {
            // The keyring couldn't be read (make_tokens): Refresh tries again without a sign-in.
            set_state(acct, AccountState::NeedsSignIn, e.message);
        }
    }

    Result<std::string> store_client(const ImportedClient& c) {
        if (auto p = secrets()->put(kSecretClient, c.client_id, c.client_secret, "mpvx: Google OAuth client"); !p) return std::unexpected(p.error());
        std::string slug;
        change_registry([&](Registry& r) {
            if (const auto* const existing = r.client_by_client_id(c.client_id)) {
                slug = existing->id;  // same client_id again: only its secret is new
            } else {
                slug = r.next_client_slug();
                r.clients.push_back({slug, c.client_id, c.project_id.empty() ? std::string("Google Cloud project") : c.project_id});
            }
        });
        notify_changed();
        return slug;
    }

    // Token provider that refreshes with the client secret from the store. The secret is read once
    // and kept in memory, so a keyring that locks again mid-session can't break the account.
    std::shared_ptr<TokenProvider> make_tokens(const std::string& acct, const std::string& client_id,
                                               std::shared_ptr<std::string> refresh_token) {
        auto weak = weak_from_this();
        // Only the refresher uses it, and TokenProvider runs one refresh at a time.
        auto client_secret = std::make_shared<std::string>();
        auto tp = std::make_shared<TokenProvider>(
            [weak, client_id, refresh_token, client_secret]() -> Result<std::pair<std::string, int64_t>> {
                auto self = weak.lock();
                if (!self) return fail(ErrorCode::Cancelled, "Shutting down.");
                const bool cached = !client_secret->empty();
                if (!cached) {
                    auto secret = self->secrets()->get(kSecretClient, client_id);
                    if (!secret && secret.error().code == ErrorCode::NotFound) {
                        return fail(ErrorCode::InvalidClient, "Your OAuth client was deleted or its secret changed.");
                    }
                    // Locked, dismissed or unreachable keyring: not a permanent failure.
                    if (!secret) return fail(ErrorCode::Unsupported, secret.error().message);
                    *client_secret = *secret;
                }
                auto t = oauth::refresh(self->opt_.endpoints, client_id, *client_secret, *refresh_token);
                if (!t && t.error().code == ErrorCode::InvalidClient && cached) {
                    // The client may have been imported again with a new secret.
                    auto secret = self->secrets()->get(kSecretClient, client_id);
                    if (secret && *secret != *client_secret) {
                        *client_secret = *secret;
                        t = oauth::refresh(self->opt_.endpoints, client_id, *client_secret, *refresh_token);
                    }
                }
                if (!t) return std::unexpected(t.error());
                return std::pair{t->access_token, t->expires_in};
            },
            TokenProvider::Clock{}, opt_.backoff_scale);
        tp->on_refresh_result = [weak, acct](const std::optional<Error>& e) {
            auto self = weak.lock();
            if (!self) return;
            if (e) {
                self->note_error(acct, *e);
            } else {
                self->set_state(acct, AccountState::Connected);
            }
        };
        return tp;
    }

    // Per-account context: created on demand (also for roots of unknown accounts: the source then
    // reports Missing until the account signs in).
    std::shared_ptr<AccountContext> ctx_for(const std::string& acct, bool create) {
        std::lock_guard lock(ctx_mu_);
        if (auto it = ctx_.find(acct); it != ctx_.end()) return it->second;
        if (!create || !is_drive_id(acct)) return nullptr;
        auto c = std::make_shared<AccountContext>();
        c->account = acct;
        c->index = std::make_shared<DriveIndex>(acct, index_file(acct));
        auto weak = weak_from_this();
        c->info = [weak, acct]() -> std::optional<Account> {
            auto self = weak.lock();
            return self ? self->account(acct) : std::nullopt;
        };
        c->frame_grabs_allowed = [weak]() {
            auto self = weak.lock();
            return self && self->prefs().frame_thumbnails && !self->metered();
        };
        c->shared_drive_name = [weak, acct](std::string_view id) {
            auto self = weak.lock();
            if (!self) return std::string();
            std::lock_guard mu_lock(self->mu_);
            auto it = self->drive_names_.find(acct + "/" + std::string(id));
            return it == self->drive_names_.end() ? std::string() : it->second;
        };
        return ctx_[acct] = std::move(c);
    }

    bool metered() {
        std::lock_guard lock(metered_mu_);
        const auto now = std::chrono::steady_clock::now();
        if (now - metered_at_ > std::chrono::seconds(60)) {
            metered_ = platform::network_metered();
            metered_at_ = now;
        }
        return metered_;
    }

    void probe_tools() {
        const std::string v = probe_ytdlp_version(ytdlp_config().binary);  // once per session (§7.6)
        ffmpeg_.store(!find_executable("ffmpeg").empty());
        {
            std::lock_guard lock(mu_);
            ytdlp_version_ = v;
        }
        notify_changed();
    }

    void startup() {
        (void)secrets();
        for (const auto& a : accounts()) {
            auto c = ctx_for(a.id, true);
            (void)c->index->load();  // the cache shows the library immediately, no network
            check_account(a.id);
        }
        notify_library();
        // Starts yt-dlp, which can take a second: after the library is shown, before transfers need it.
        probe_tools();
        transfers_->start();
        for (const auto& a : accounts()) sync_account(a.id);
    }

    // Loads the refresh token and validates it with about.get (also refreshes quota).
    void check_account(const std::string& acct) {
        const auto a = account(acct);
        if (!a) return;
        std::string client_id;
        {
            std::lock_guard lock(mu_);
            if (auto* c = reg_.client(a->client)) client_id = c->client_id;
        }
        auto c = ctx_for(acct, true);
        bool outdated = false;
        {
            std::lock_guard lock(ctx_mu_);
            outdated = outdated_.erase(acct) > 0;
        }
        if (outdated || !c->api()) {
            auto rt = secrets()->get(kSecretRefresh, acct);
            if (!rt) {
                {
                    std::lock_guard lock(ctx_mu_);
                    outdated_.insert(acct);
                }
                set_state(acct, AccountState::NeedsSignIn,
                          rt.error().code == ErrorCode::NotFound ? "Sign in to connect this account." : rt.error().message);
                return;
            }
            auto tp = make_tokens(acct, client_id, std::make_shared<std::string>(*rt));
            std::lock_guard lock(ctx_mu_);
            c->set_api(std::make_shared<DriveApi>(opt_.endpoints, tp, opt_.backoff_scale, &cancel_));
        }
        auto about = c->api()->about();
        if (!about) {
            note_error(acct, about.error());
            return;
        }
        {
            std::lock_guard lock(mu_);
            if (auto* x = reg_.account(acct)) {
                if (about->user.emailAddress) x->email = *about->user.emailAddress;
                if (about->user.displayName) x->display_name = *about->user.displayName;
                if (about->storageQuota) {
                    x->quota_limit = about->storageQuota->limit ? parse_u64(*about->storageQuota->limit).value_or(0) : 0;
                    x->quota_usage = about->storageQuota->usage ? parse_u64(*about->storageQuota->usage).value_or(0) : 0;
                }
            }
        }
        set_state(acct, AccountState::Connected);
    }

    // Drive's change feed can lag an upload by seconds to minutes, so a sync right after a save
    // often misses the new file: fetch it directly and put it in the index (§6.4).
    void index_uploaded(const std::string& acct, const std::string& file_id) {
        auto c = ctx_for(acct, false);
        if (!c || !c->api() || !is_drive_id(file_id)) return;
        auto f = c->api()->get_file(file_id, kCandidateFields);
        if (!f || f->trashed.value_or(false)) return;
        auto n = node_from_wire(*f);
        if (!n) return;
        c->index->upsert(std::move(*n));
        notify_library();
    }

    void schedule_sync(const std::string& acct) {
        io_.post([self = shared_from_this(), acct] { self->sync_account(acct); });
    }

    void sync_account(const std::string& acct) {
        auto c = ctx_for(acct, false);
        const auto a = account(acct);
        if (!c || !c->api() || !a || a->state != AccountState::Connected || !(a->can_read || a->can_write)) return;
        std::set<Corpus> corpora;
        {
            std::lock_guard lock(mu_);
            if (auto it = wanted_.find(acct); it != wanted_.end()) corpora = it->second;
        }
        if (corpora.empty()) return;
        std::lock_guard sync_lock(sync_mu_);  // one sync at a time
        // Publish pages progressively, at most every 500 ms (§6.3). The index only reports a
        // page when it changed something, so a sync with nothing new (focus, after a save,
        // the 1-minute refresh) never makes the library rescan and the picker rebuild.
        auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        bool unpublished = false;
        auto r = c->index->sync(*c->api(), corpora, &cancel_, [&] {
            unpublished = true;
            if (std::chrono::steady_clock::now() - last > std::chrono::milliseconds(500)) {
                last = std::chrono::steady_clock::now();
                unpublished = false;
                notify_library();
            }
        });
        if (unpublished) notify_library();  // pages that arrived after the last publish
        if (!r) note_error(acct, r.error());
    }

    Result<Account> run_sign_in(const std::string& client_slug, const std::optional<std::string>& reconnect, ScopeSet scopes);
    void do_remove_account(const std::string& acct);
    Result<std::string> ensure_mpvx_folder(const std::string& acct);
    void fetch_avatar(const std::string& acct, const std::string& url);
    Result<std::string> resolve_info(const std::string& url, const std::string& format);

    CloudOptions opt_;
    mutable std::mutex mu_;  // reg_, prefs_, wanted_, drive_names_, ytdlp_version_
    Registry reg_;  // what is saved of it changes in change_registry() only
    RegistryFile registry_file_{opt_.state_dir / "cloud-accounts.json"};
    CloudPrefs prefs_;
    std::map<std::string, std::set<Corpus>> wanted_;
    std::map<std::string, std::string> drive_names_;
    std::string ytdlp_version_;
    std::chrono::steady_clock::time_point last_refresh_{};
    std::atomic<bool> ffmpeg_{false};

    std::mutex secrets_mu_;
    std::shared_ptr<SecretStore> secrets_;
    std::atomic<bool> fallback_{false};

    std::mutex ctx_mu_;  // ctx_, outdated_
    std::set<std::string> outdated_;  // accounts that another window has changed: check_account() connects them anew
    std::map<std::string, std::shared_ptr<AccountContext>> ctx_;
    std::mutex sync_mu_;

    std::mutex cb_mu_;
    std::function<void()> on_changed_;
    std::function<void()> on_library_changed_;
    std::function<void(const TransferView&)> on_transfer_finished_;

    mutable std::mutex stream_mu_;
    std::map<std::string, Error> stream_errors_;
    std::set<std::string> abuse_ok_;
    std::vector<std::unique_ptr<HandleCtx>> handles_;

    std::mutex metered_mu_;
    bool metered_{false};
    std::chrono::steady_clock::time_point metered_at_{};

    std::mutex resolved_mu_;
    static constexpr std::size_t kRecentSaves = 4;  // one save dialog: the latest is the one in use
    RecentCache<std::string> resolved_{kRecentSaves, std::chrono::minutes(10)};  // url+format → info json (dedupe check → save)
    // url → (title, entries), preview → save. No age limit: the dialog can stay open for long.
    RecentCache<std::pair<std::string, std::vector<wire::ytdlp::PlaylistEntry>>> playlists_{kRecentSaves};

    std::atomic<bool> signin_cancel_{false};
    std::atomic<bool> signing_in_{false};
    std::thread signin_thread_;
    std::atomic<bool> cancel_{false};
    std::atomic<bool> shut_{false};
    std::unique_ptr<TransferQueue> transfers_;
    Executor io_{2};
};

// --- Sign-in ---------------------------------------------------------------------------------

Result<Account> ServiceImpl::run_sign_in(const std::string& client_slug, const std::optional<std::string>& reconnect,
                                         ScopeSet scopes) {
    std::string client_id;
    std::string login_hint;
    {
        std::lock_guard lock(mu_);
        auto* c = reg_.client(client_slug);
        if (!c) return fail(ErrorCode::Invalid, "Import an OAuth client first.");
        client_id = c->client_id;
        if (reconnect) {
            if (auto* a = reg_.account(*reconnect)) login_hint = a->email;
        }
    }
    auto secret = secrets()->get(kSecretClient, client_id);
    if (!secret && secret.error().code == ErrorCode::NotFound) {
        return fail(ErrorCode::InvalidClient, "The client secret is missing. Import client_secret.json again.");
    }
    if (!secret) return std::unexpected(secret.error());

    auto listener = oauth::LoopbackListener::bind();
    if (!listener) return std::unexpected(listener.error());
    const std::string verifier = oauth::make_verifier();
    const std::string state = oauth::random_token(32);
    const std::string url = oauth::authorization_url(
        opt_.endpoints, {client_id, listener->redirect_uri(), scopes, oauth::challenge_s256(verifier), state, login_hint});
    opt_.open_browser(url);

    auto code = listener->wait_for_code(state, opt_.signin_timeout_s, signin_cancel_);
    if (!code) {
        Error e = code.error();
        if (e.reason == "admin_policy_enforced" || e.reason == "access_denied") {
            e.message = "Your organization blocks apps it hasn't approved. Create an OAuth client in a Cloud project "
                        "owned by your organization, then add this account with that client.";
            if (e.reason == "access_denied") {
                e.message = "Google refused the sign-in. If this is a Workspace account, your organization may block "
                            "apps it hasn't approved: use an OAuth client from a Cloud project it owns.";
            }
        }
        return std::unexpected(e);
    }
    auto tokens = oauth::exchange_code(opt_.endpoints, client_id, *secret, *code, verifier, listener->redirect_uri());
    if (!tokens) return std::unexpected(tokens.error());
    const auto granted = oauth::parse_scopes(tokens->scope);
    if (!granted.read && !granted.write) {
        (void)oauth::revoke(opt_.endpoints, tokens->refresh_token.empty() ? tokens->access_token : tokens->refresh_token);
        return fail(ErrorCode::Invalid, "mpvx needs at least read access to your Drive.");
    }
    if (tokens->refresh_token.empty()) {
        return fail(ErrorCode::Invalid, "Google did not let mpvx stay signed in. Try again.");
    }

    // Identity (§4.3 step 8).
    auto tp_refresh = std::make_shared<std::string>(tokens->refresh_token);
    auto probe_tp = std::make_shared<TokenProvider>(
        [] { return Result<std::pair<std::string, int64_t>>(fail(ErrorCode::NeedsSignIn, "")); });
    probe_tp->set_token(tokens->access_token, tokens->expires_in);
    DriveApi probe(opt_.endpoints, probe_tp, opt_.backoff_scale, &signin_cancel_);
    auto about = probe.about();
    if (!about) return std::unexpected(about.error());
    const std::string acct = about->user.permissionId;
    if (!is_drive_id(acct)) return fail(ErrorCode::Parse, "Google sent an unexpected account ID.");
    const std::string email = about->user.emailAddress.value_or("");

    if (auto p = secrets()->put(kSecretRefresh, acct, tokens->refresh_token, std::format("mpvx: Google Drive ({})", email)); !p) {
        return std::unexpected(p.error());
    }
    std::optional<Account> result;
    change_registry([&](Registry& r) {
        const auto* const c = r.client_by_client_id(client_id);
        if (!c) return;
        Account* a = r.account(acct);
        if (!a) {  // new account; an existing permissionId is a reconnect that keeps its roots
            a = &r.accounts.emplace_back();
            a->id = acct;
            a->added_at = now_s();
        }
        a->client = c->id;
        a->email = email;
        a->display_name = about->user.displayName.value_or("");
        a->photo_url = about->user.photoLink.value_or("");
        a->scopes = granted.full ? ScopeSet::Full : ScopeSet::ReadAndAppFiles;
        a->can_read = granted.read;
        a->can_write = granted.write;
        a->state = AccountState::Connected;
        a->status_message.clear();
        a->last_used_at = now_s();
        if (about->storageQuota) {
            a->quota_limit = about->storageQuota->limit ? parse_u64(*about->storageQuota->limit).value_or(0) : 0;
            a->quota_usage = about->storageQuota->usage ? parse_u64(*about->storageQuota->usage).value_or(0) : 0;
        }
        if (!r.default_target && a->can_write) r.default_target = SaveTarget{acct, "", "mpvx"};
        result = *a;
    });
    if (!result) {
        (void)oauth::revoke(opt_.endpoints, tokens->refresh_token);
        (void)secrets()->erase(kSecretRefresh, acct);
        return fail(ErrorCode::Invalid, "This OAuth client was removed meanwhile, in another mpvx window.");
    }
    {
        auto c = ctx_for(acct, true);
        auto tp = make_tokens(acct, client_id, tp_refresh);
        tp->set_token(tokens->access_token, tokens->expires_in);
        std::lock_guard lock(ctx_mu_);
        c->set_api(std::make_shared<DriveApi>(opt_.endpoints, tp, opt_.backoff_scale, &cancel_));
    }
    notify_changed();
    notify_library();
    transfers_->poke();
    if (!result->photo_url.empty()) fetch_avatar(acct, result->photo_url);
    schedule_sync(acct);
    return *result;
}

void ServiceImpl::fetch_avatar(const std::string& acct, const std::string& url) {
    if (!url.starts_with("https://")) return;
    HttpRequest req;
    req.url = url;
    req.timeout_ms = 15'000;
    auto r = http_perform(req);
    if (!r || r->status != 200 || r->body.empty() || r->body.size() > (2u << 20)) return;
    const auto path = avatar_file(acct);
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (!write_file_atomic(path, r->body, false)) return;
    {
        std::lock_guard lock(mu_);
        if (auto* a = reg_.account(acct)) a->avatar_path = path;
    }
    notify_changed();
    notify_library();
}

void ServiceImpl::do_remove_account(const std::string& acct) {
    auto s = secrets();
    if (auto rt = s->get(kSecretRefresh, acct)) (void)oauth::revoke(opt_.endpoints, *rt);  // best effort (§4.5)
    (void)s->erase(kSecretRefresh, acct);
    for (const auto& t : transfers_->views()) {
        if (t.account != acct) continue;
        transfers_->cancel(t.id);
        transfers_->remove(t.id);
    }
    {
        std::lock_guard lock(ctx_mu_);
        ctx_.erase(acct);
    }
    std::error_code ec;
    std::filesystem::remove(index_file(acct), ec);
    std::filesystem::remove(avatar_file(acct), ec);
    change_registry([&](Registry& r) {
        std::erase_if(r.accounts, [&](const Account& a) { return a.id == acct; });
        if (r.default_target && r.default_target->account == acct) r.default_target.reset();
        wanted_.erase(acct);  // mu_ is held
    });
    notify_changed();
    notify_library();
}

Result<std::string> ServiceImpl::ensure_mpvx_folder(const std::string& acct) {
    const auto known = [&] { return account(acct).value_or(Account{}).mpvx_folder_id; };
    if (known().empty()) change_registry({});  // another window may have made it
    if (auto folder = known(); !folder.empty()) return folder;
    auto c = ctx_for(acct, false);
    if (!c || !c->api()) return fail(ErrorCode::NeedsSignIn, "This account needs to sign in again.");
    // An app-created folder named "mpvx" in My Drive: drive.file can always write to it (§7.8).
    auto f = c->api()->create_folder("mpvx", "root");
    if (!f) return std::unexpected(f.error());
    std::string out = f->id;
    change_registry([&](Registry& r) {
        auto* const a = r.account(acct);
        if (!a) return;
        a->app_folders.push_back(f->id);
        if (a->mpvx_folder_id.empty()) a->mpvx_folder_id = f->id;
        out = a->mpvx_folder_id;
    });
    return out;
}

// --- Streaming -------------------------------------------------------------------------------

namespace {

struct HandleCtx {
    ServiceImpl* impl;
    mpv_handle* handle;
    bool is_player;
};

struct StreamCookie {
    std::unique_ptr<DriveStream> stream;
    std::string uri;
    ServiceImpl* impl;
    bool is_player;
    bool failed{false};  // as last recorded
};

int64_t s_read(void* cookie, char* buf, uint64_t n) {
    auto* c = static_cast<StreamCookie*>(cookie);
    const int64_t r = c->stream->read(buf, n);
    if (!c->is_player || (r < 0) == c->failed) return r;
    if (r < 0) {
        const auto e = c->stream->error();
        if (!e || e->code == ErrorCode::Cancelled) return r;
        c->impl->record_stream_error(c->uri, *e);
    } else {
        c->impl->forget_stream_error(c->uri);  // after a seek, it works again
    }
    c->failed = r < 0;
    return r;
}
int64_t s_seek(void* cookie, int64_t off) {
    const int64_t r = static_cast<StreamCookie*>(cookie)->stream->seek(off);
    return r < 0 ? static_cast<int64_t>(MPV_ERROR_GENERIC) : r;
}
int64_t s_size(void* cookie) { return static_cast<StreamCookie*>(cookie)->stream->size(); }
void s_close(void* cookie) { delete static_cast<StreamCookie*>(cookie); }
void s_cancel(void* cookie) { static_cast<StreamCookie*>(cookie)->stream->cancel(); }

int s_open(void* user, char* uri, mpv_stream_cb_info* info) {
    auto* hc = static_cast<HandleCtx*>(user);
    return hc->impl->open_stream(uri, info, hc);
}

} // namespace

void ServiceImpl::register_gdrive(mpv_handle* handle, bool is_player) {
    if (!handle) return;
    auto hc = std::make_unique<HandleCtx>(HandleCtx{this, handle, is_player});
    mpv_stream_cb_add_ro(handle, "gdrive", hc.get(), &s_open);
    std::lock_guard lock(stream_mu_);
    handles_.push_back(std::move(hc));
}

int ServiceImpl::open_stream(char* uri_c, mpv_stream_cb_info* info, HandleCtx* hc) {
    const std::string uri(uri_c);
    if (hc->is_player) forget_stream_error(uri);
    const auto failed = [&](const Error& e) {
        if (hc->is_player) record_stream_error(uri, e);
    };
    const auto u = parse_cloud_uri(uri);
    if (!u || u->kind != CloudUriKind::File) {
        failed(Error{ErrorCode::Invalid, "This isn't a Google Drive file address."});
        return MPV_ERROR_LOADING_FAILED;
    }
    const auto a = account(u->account);
    auto c = ctx_for(u->account, false);
    if (!a || !c || !c->api()) {
        failed(Error{ErrorCode::Unsupported, "Connect Google Drive to play this file."});
        return MPV_ERROR_LOADING_FAILED;
    }
    if (a->state == AccountState::NeedsSignIn) {
        failed(Error{ErrorCode::NeedsSignIn, std::format("{} needs to sign in again.", a->email)});
        return MPV_ERROR_LOADING_FAILED;
    }
    // files.get with a hard 10 s budget (§5.2).
    HttpRequest req;
    req.url = std::format("{}/files/{}?supportsAllDrives=true&fields={}", opt_.endpoints.api, u->id,
                          url_escape("id,name,size,mimeType,md5Checksum,headRevisionId"));
    req.timeout_ms = 10'000;
    auto meta = c->api()->call_json<wire::File>(std::move(req));
    if (!meta) {
        Error e = meta.error();
        if (e.code == ErrorCode::NotFound) e.message = std::format("This file is no longer available to {}.", a->email);
        note_error(u->account, e);
        failed(e);
        return MPV_ERROR_LOADING_FAILED;
    }
    const auto size = meta->size ? parse_u64(*meta->size) : std::nullopt;
    if (!size || *size == 0) {
        failed(Error{ErrorCode::Unsupported, "This Drive file can't be played."});
        return MPV_ERROR_LOADING_FAILED;
    }
    bool ack = false;
    {
        std::lock_guard lock(stream_mu_);
        ack = abuse_ok_.contains(u->id);
    }
    StreamParams sp;
    sp.backoff_scale = opt_.backoff_scale;
    auto* cookie = new StreamCookie{std::make_unique<DriveStream>(c->api(), u->id, *size, ack, sp), uri, this, hc->is_player};
    info->cookie = cookie;
    info->read_fn = &s_read;
    info->seek_fn = &s_seek;
    info->size_fn = &s_size;
    info->close_fn = &s_close;
    info->cancel_fn = &s_cancel;
    // Subtitles are opened during the video, which keeps its title.
    if (hc->is_player && meta->name && classify(*meta->name, meta->mimeType.value_or("")) != NodeKind::Subtitle) {
        // Per-file, so the title bar never shows a URI and the next file starts clean.
        const char* name = meta->name->c_str();
        mpv_set_property_async(hc->handle, 0, "file-local-options/force-media-title", MPV_FORMAT_STRING, &name);
    }
    {
        std::lock_guard lock(mu_);
        if (auto* x = reg_.account(u->account)) x->last_used_at = now_s();
    }
    return 0;
}

void ServiceImpl::resolve_drive_link(std::string url, Callback<CloudUri> done) {
    io_.post([self = shared_from_this(), url = std::move(url), done = std::move(done)] {
        const auto link = parse_drive_link(url);
        if (!link) return finish(done, Result<CloudUri>(fail(ErrorCode::Invalid, "This isn't a Google Drive link.")));
        auto accts = self->accounts();
        std::ranges::sort(accts, [](const Account& a, const Account& b) { return a.last_used_at > b.last_used_at; });
        for (const auto& a : accts) {
            if (a.state != AccountState::Connected) continue;
            auto c = self->ctx_for(a.id, false);
            if (!c || !c->api()) continue;
            auto f = c->api()->get_file(link->id, "id,name,mimeType");
            if (!f) continue;
            const bool folder = link->folder || f->mimeType == kFolderMime;
            return finish(done, Result<CloudUri>(CloudUri{folder ? CloudUriKind::Folder : CloudUriKind::File, a.id, link->id}));
        }
        finish(done, Result<CloudUri>(fail(ErrorCode::NotFound, "None of your connected accounts can open this file.")));
    });
}

void ServiceImpl::find_sidecar_subtitles(std::string uri, Callback<std::vector<std::string>> done) {
    io_.post([self = shared_from_this(), uri = std::move(uri), done = std::move(done)] {
        const auto u = parse_cloud_uri(uri);
        auto c = u ? self->ctx_for(u->account, false) : nullptr;
        if (!u || !c || !c->api()) return finish(done, Result<std::vector<std::string>>(std::vector<std::string>{}));
        std::string name;
        std::string parent;
        if (auto n = c->index->node(u->id); n && !n->parents.empty()) {
            name = n->name;
            parent = n->parents.front();
        } else {
            auto f = c->api()->get_file(u->id, "name,parents");
            if (!f || !f->name || !f->parents || f->parents->empty()) {
                return finish(done, Result<std::vector<std::string>>(std::vector<std::string>{}));
            }
            name = *f->name;
            parent = f->parents->front();
        }
        const auto dot = name.rfind('.');
        const std::string base = dot == std::string::npos ? name : name.substr(0, dot);
        std::vector<std::pair<std::string, std::string>> siblings;  // id, name
        bool from_index = false;
        c->index->children(parent, [&](const IndexNode& n) {
            from_index = true;
            if (n.kind == NodeKind::Subtitle) siblings.emplace_back(n.id, n.name);
            return true;
        });
        if (!from_index) {
            ListQuery q;
            q.q = std::format("'{}' in parents and trashed=false", parent);
            q.fields = "files(id,name,mimeType)";
            q.page_size = 1000;
            if (auto list = c->api()->list(q)) {
                for (const auto& f : list->files) {
                    if (f.name && classify(*f.name, f.mimeType.value_or("")) == NodeKind::Subtitle) siblings.emplace_back(f.id, *f.name);
                }
            }
        }
        std::vector<std::string> out;
        for (const auto& [id, n] : siblings) {
            if (n.starts_with(base)) out.push_back(format_cloud_uri({CloudUriKind::File, u->account, id}));
        }
        finish(done, Result<std::vector<std::string>>(std::move(out)));
    });
}

// --- Library ---------------------------------------------------------------------------------

std::shared_ptr<LibrarySource> ServiceImpl::make_source(std::string_view root_uri) {
    const auto u = parse_cloud_uri(root_uri);
    if (!u || !u->is_library_root()) return nullptr;
    auto c = ctx_for(u->account, true);
    if (!c) return nullptr;
    const Corpus corpus = u->kind == CloudUriKind::Drive ? "drive:" + u->id : std::string("user");
    bool fresh = false;
    {
        std::lock_guard lock(mu_);
        fresh = wanted_[u->account].insert(corpus).second;
    }
    if (fresh) {
        io_.post([self = shared_from_this(), acct = u->account, kind = u->kind, id = u->id] {
            auto ctx = self->ctx_for(acct, false);
            if (ctx && ctx->index->empty() && ctx->index->load()) self->notify_library();
            if (kind == CloudUriKind::Drive && ctx && ctx->api()) {
                // Shared drive names for display (drives.list).
                if (auto d = ctx->api()->drives({})) {
                    std::lock_guard lock(self->mu_);
                    for (const auto& x : d->drives) self->drive_names_[acct + "/" + x.id] = x.name.value_or("");
                }
            }
            self->sync_account(acct);
        });
    }
    return std::make_shared<DriveSource>(c, *u);
}

std::pair<std::string, std::string> ServiceImpl::describe_root(std::string_view root_uri) const {
    const auto u = parse_cloud_uri(root_uri);
    if (!u) return {"Google Drive folder", ""};
    const auto a = account(u->account);
    std::string detail = a ? a->email : std::string("Account not connected");
    std::string name;
    switch (u->kind) {
        case CloudUriKind::Root: name = "My Drive"; break;
        case CloudUriKind::SharedWithMe: name = "Shared with me"; break;
        case CloudUriKind::Drive: {
            std::lock_guard lock(mu_);
            auto it = drive_names_.find(u->account + "/" + u->id);
            name = it != drive_names_.end() && !it->second.empty() ? it->second + " (Shared drive)" : "Shared drive";
            break;
        }
        case CloudUriKind::Folder: {
            name = a && a->mpvx_folder_id == u->id ? std::string("mpvx") : std::string("Google Drive folder");
            auto* self = const_cast<ServiceImpl*>(this);
            if (auto c = self->ctx_for(u->account, false)) {
                if (auto n = c->index->node(u->id)) name = n->name;
            }
            break;
        }
        case CloudUriKind::File: break;
    }
    return {name, detail};
}

void ServiceImpl::list_folders(std::string acct, std::string parent, Callback<std::vector<FolderEntry>> done) {
    io_.post([self = shared_from_this(), acct = std::move(acct), parent = std::move(parent), done = std::move(done)] {
        auto c = self->ctx_for(acct, false);
        const auto a = self->account(acct);
        if (!c || !c->api() || !a) {
            return finish(done, Result<std::vector<FolderEntry>>(fail(ErrorCode::NeedsSignIn, "Sign in to browse this Drive.")));
        }
        auto writable = [&](const std::string& id) {
            return a->scopes == ScopeSet::Full || std::ranges::find(a->app_folders, id) != a->app_folders.end();
        };
        std::vector<FolderEntry> out;
        ListQuery q;
        q.fields = "nextPageToken,files(id,name)";
        q.order_by = "name";
        if (parent == "shared-with-me") {
            q.q = "sharedWithMe and mimeType = 'application/vnd.google-apps.folder' and trashed = false";
        } else if (parent.starts_with("drive:")) {
            const std::string d = parent.substr(6);
            if (!is_drive_id(d)) return finish(done, Result<std::vector<FolderEntry>>(fail(ErrorCode::Invalid, "Invalid folder.")));
            q.corpora = "drive";
            q.drive_id = d;
            q.q = std::format("'{}' in parents and mimeType = 'application/vnd.google-apps.folder' and trashed = false", d);
        } else {
            if (parent != "root" && !is_drive_id(parent)) {
                return finish(done, Result<std::vector<FolderEntry>>(fail(ErrorCode::Invalid, "Invalid folder.")));
            }
            q.q = std::format("'{}' in parents and mimeType = 'application/vnd.google-apps.folder' and trashed = false", parent);
        }
        do {
            auto page = c->api()->list(q);
            if (!page) {
                self->note_error(acct, page.error());
                return finish(done, Result<std::vector<FolderEntry>>(std::unexpected(page.error())));
            }
            for (const auto& f : page->files) {
                if (!f.name) continue;
                const bool app = std::ranges::find(a->app_folders, f.id) != a->app_folders.end();
                out.push_back({f.id, *f.name, app, writable(f.id)});
            }
            q.page_token = page->nextPageToken.value_or("");
        } while (!q.page_token.empty() && out.size() < 5000);
        finish(done, Result<std::vector<FolderEntry>>(std::move(out)));
    });
}

void ServiceImpl::list_shared_drives(std::string acct, Callback<std::vector<SharedDrive>> done) {
    io_.post([self = shared_from_this(), acct = std::move(acct), done = std::move(done)] {
        auto c = self->ctx_for(acct, false);
        if (!c || !c->api()) return finish(done, Result<std::vector<SharedDrive>>(std::vector<SharedDrive>{}));
        std::vector<SharedDrive> out;
        std::string token;
        do {
            auto page = c->api()->drives(token);
            if (!page) return finish(done, Result<std::vector<SharedDrive>>(std::unexpected(page.error())));
            std::lock_guard lock(self->mu_);
            for (const auto& d : page->drives) {
                out.push_back({d.id, d.name.value_or("")});
                self->drive_names_[acct + "/" + d.id] = d.name.value_or("");
            }
            token = page->nextPageToken.value_or("");
        } while (!token.empty());
        finish(done, Result<std::vector<SharedDrive>>(std::move(out)));
    });
}

void ServiceImpl::create_folder(std::string acct, std::string parent, std::string name, Callback<FolderEntry> done) {
    io_.post([self = shared_from_this(), acct = std::move(acct), parent = std::move(parent), name = std::move(name),
              done = std::move(done)] {
        auto c = self->ctx_for(acct, false);
        if (!c || !c->api()) return finish(done, Result<FolderEntry>(fail(ErrorCode::NeedsSignIn, "Sign in first.")));
        std::string clean;
        for (char raw : name) {
            const auto ch = static_cast<unsigned char>(raw);
            if (ch >= 0x20 && ch != 0x7f) clean.push_back(raw);
        }
        if (clean.empty()) return finish(done, Result<FolderEntry>(fail(ErrorCode::Invalid, "Enter a folder name.")));
        const std::string p = parent.starts_with("drive:") ? parent.substr(6) : parent;
        auto f = c->api()->create_folder(clean.substr(0, 200), p);
        if (!f) return finish(done, Result<FolderEntry>(std::unexpected(f.error())));
        self->change_registry([&](Registry& r) {
            if (auto* a = r.account(acct)) a->app_folders.push_back(f->id);
        });
        finish(done, Result<FolderEntry>(FolderEntry{f->id, f->name.value_or(clean), true, true}));
    });
}

std::vector<std::string> ServiceImpl::accounts_with_file(std::string_view file_id) const {
    auto accts = accounts();
    std::ranges::sort(accts, [](const Account& a, const Account& b) { return a.last_used_at > b.last_used_at; });
    std::vector<std::string> out;
    auto* self = const_cast<ServiceImpl*>(this);
    for (const auto& a : accts) {
        auto c = self->ctx_for(a.id, false);
        if (c && c->index->contains(file_id)) out.push_back(a.id);
    }
    return out;
}

// --- Save ------------------------------------------------------------------------------------

Result<std::string> ServiceImpl::resolve_info(const std::string& url, const std::string& format) {
    const std::string key = url + "\x1f" + format;
    {
        std::lock_guard lock(resolved_mu_);
        if (auto json = resolved_.find_fresh(key)) return *std::move(json);
    }
    auto pr = run_process(resolve_argv(ytdlp_config(), url, format, false), true, {}, &cancel_);
    if (!pr) return std::unexpected(pr.error());
    if (pr->exit_code != 0) {
        std::string line;
        for (const auto& l : pr->tail) {
            if (l.starts_with("ERROR:")) line = l;
        }
        if (ytdlp_version().empty()) return fail(ErrorCode::Process, "yt-dlp not found. Install it to save videos.");
        return fail(ErrorCode::Process, std::format("{} Updating yt-dlp often fixes this.", line.empty() ? "yt-dlp failed." : line), 0, line);
    }
    std::lock_guard lock(resolved_mu_);
    resolved_.put(key, pr->stdout_data);
    return pr->stdout_data;
}

void ServiceImpl::check_duplicate(SaveRequest req, Callback<std::optional<DuplicateInfo>> done) {
    io_.post([self = shared_from_this(), req = std::move(req), done = std::move(done)] {
        using R = Result<std::optional<DuplicateInfo>>;
        auto c = self->ctx_for(req.target.account, false);
        if (!c || !c->api()) return finish(done, R(fail(ErrorCode::NeedsSignIn, "Choose a connected account.")));
        std::string key;
        if (auto link = parse_drive_link(req.url)) {
            key = "gdrive:" + link->id;
        } else {
            std::string json = req.ytdl_json;
            const std::string fmt = effective_format(req.format.empty() ? self->prefs().save_format : req.format, self->ffmpeg_.load());
            if (json.empty()) {
                auto r = self->resolve_info(req.url, fmt);
                if (!r) return finish(done, R(std::unexpected(r.error())));
                json = *r;
            }
            auto info = parse_info_json(json);
            if (!info) return finish(done, R(std::unexpected(info.error())));
            if (info->_type == "playlist") return finish(done, R(std::nullopt));
            auto plan = plan_transfer(*info);
            if (!plan) return finish(done, R(std::unexpected(plan.error())));  // live / DRM refused before queueing
            key = plan->source_key;
        }
        if (key.empty()) return finish(done, R(std::nullopt));
        auto found = c->api()->find_by_app_property("mpvx_src", key);
        if (!found || found->files.empty()) return finish(done, R(std::nullopt));
        const auto& f = found->files.front();
        DuplicateInfo d;
        d.file_id = f.id;
        d.web_view_link = f.webViewLink.value_or("");
        d.created_at = f.createdTime ? parse_rfc3339_ns(*f.createdTime) / 1'000'000'000 : 0;
        d.folder_name = "Drive";
        if (f.parents && !f.parents->empty()) {
            if (auto p = c->api()->get_file(f.parents->front(), "name"); p && p->name) d.folder_name = *p->name;
        }
        finish(done, R(std::optional<DuplicateInfo>(std::move(d))));
    });
}

void ServiceImpl::preview_playlist(std::string url, Callback<std::optional<PlaylistPreview>> done) {
    io_.post([self = shared_from_this(), url = std::move(url), done = std::move(done)] {
        using R = Result<std::optional<PlaylistPreview>>;
        if (parse_drive_link(url)) return finish(done, R(std::nullopt));
        auto pr = run_process(resolve_argv(self->ytdlp_config(), url, {}, /*flat_playlist=*/true), true, {}, &self->cancel_);
        if (!pr) return finish(done, R(std::unexpected(pr.error())));
        if (pr->exit_code != 0) return finish(done, R(std::nullopt));
        auto pl = parse_playlist_json(pr->stdout_data);
        if (!pl || pl->_type != "playlist" || !pl->entries || pl->entries->empty()) return finish(done, R(std::nullopt));
        PlaylistPreview p;
        p.title = pl->title.value_or("Playlist");
        for (const auto& e : *pl->entries) p.entries.push_back(e.title.value_or(e.url.value_or("")));
        {
            std::lock_guard lock(self->resolved_mu_);
            self->playlists_.put(url, {p.title, *pl->entries});
        }
        finish(done, R(std::optional<PlaylistPreview>(std::move(p))));
    });
}

void ServiceImpl::save(SaveRequest req, Callback<std::vector<std::string>> done) {
    io_.post([self = shared_from_this(), req = std::move(req), done = std::move(done)] {
        using R = Result<std::vector<std::string>>;
        self->transfers_->open();  // a save can come before startup() has started the queue
        if (self->transfers_->read_only()) {
            return finish(done, R(fail(ErrorCode::Invalid, "Transfers are managed by another mpvx window.")));
        }
        const auto a = self->account(req.target.account);
        if (!a || a->state != AccountState::Connected || !a->can_write) {
            return finish(done, R(fail(ErrorCode::NeedsSignIn, "Choose an account that can save to Drive.")));
        }
        wire::TransferRecord base;
        base.account = req.target.account;
        base.folder_id = req.target.folder_id;
        base.folder_name = req.target.folder_name;
        std::vector<std::string> ids;

        if (auto link = parse_drive_link(req.url)) {
            auto c = self->ctx_for(a->id, false);
            base.kind = "copy";
            base.page_url = link->id;
            base.title = req.title;
            if (c && c->api()) {
                if (auto f = c->api()->get_file(link->id, "name,size"); f && f->name) {
                    base.title = *f->name;
                    base.total_bytes = f->size ? parse_u64(*f->size).value_or(0) : 0;
                }
            }
            ids.push_back(self->transfers_->add(base));
            return finish(done, R(std::move(ids)));
        }

        const std::string fmt = effective_format(req.format.empty() ? self->prefs().save_format : req.format, self->ffmpeg_.load());
        std::optional<std::pair<std::string, std::vector<wire::ytdlp::PlaylistEntry>>> playlist;
        {
            std::lock_guard lock(self->resolved_mu_);
            playlist = self->playlists_.find(req.url);
        }
        if (playlist) {
            // Each selected entry is its own transfer, in playlist order (§7.9).
            for (std::size_t i = 0; i < playlist->second.size(); ++i) {
                if (!req.playlist_entries.empty() &&
                    std::ranges::find(req.playlist_entries, static_cast<int>(i)) == req.playlist_entries.end()) {
                    continue;
                }
                const auto& e = playlist->second[i];
                wire::TransferRecord r = base;
                r.page_url = e.webpage_url.value_or(e.url.value_or(""));
                if (r.page_url.empty()) continue;
                r.title = e.title.value_or("");
                r.format = fmt;
                r.kind = "staged";
                if (req.into_playlist_folder) r.playlist_folder = playlist->first;
                ids.push_back(self->transfers_->add(std::move(r)));
            }
            {
                std::lock_guard lock(self->resolved_mu_);
                self->playlists_.erase(req.url);  // queued: the dialog previews again for the next save
            }
            return finish(done, R(std::move(ids)));
        }

        std::string json = req.ytdl_json;
        if (json.empty()) {
            std::lock_guard lock(self->resolved_mu_);
            json = self->resolved_.find(req.url + "\x1f" + fmt).value_or("");
        }
        if (!json.empty()) {
            auto info = parse_info_json(json);
            if (info) {
                auto plan = plan_transfer(*info);
                if (!plan) return finish(done, R(std::unexpected(plan.error())));
                base.title = plan->title;
                base.source_key = plan->source_key;
                base.kind = plan->kind == TransferKind::Staged ? "staged" : "direct";
            }
        }
        base.page_url = req.url;
        if (base.title.empty()) base.title = req.title;
        base.format = fmt;
        ids.push_back(self->transfers_->add(std::move(base), std::move(json)));
        {
            std::lock_guard lock(self->resolved_mu_);
            self->resolved_.erase(req.url + "\x1f" + fmt);  // the transfer has its own copy
        }
        finish(done, R(std::move(ids)));
    });
}

void open_external(std::string url) {
    std::thread([url = std::move(url)] { open_uri_default(url); }).detach();
}

// --- Factory ---------------------------------------------------------------------------------

std::shared_ptr<CloudService> CloudService::create(CloudOptions options) {
    std::error_code ec;
    std::filesystem::create_directories(options.state_dir, ec);
    std::filesystem::create_directories(options.cache_dir / "drive", ec);
    auto s = std::make_shared<ServiceImpl>(std::move(options));
    s->start();
    return s;
}

} // namespace mpvx::cloud
