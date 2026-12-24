#include "gdrive/plugin.hpp"

#include "cloud/accounts.hpp"
#include "cloud/json.hpp"
#include "gdrive/account_service.hpp"
#include "gdrive/calls.hpp"
#include "gdrive/library.hpp"
#include "gdrive/page.hpp"
#include "gdrive/pool.hpp"
#include "gdrive/saving.hpp"
#include "gdrive/settings.hpp"
#include "gdrive/streams.hpp"
#include "sdk/client.hpp"
#include "sdk/wire/lifecycle.hpp"
#include "sdk/wire/source.hpp"
#include "sdk/wire/ui.hpp"

#include <algorithm>
#include <atomic>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace mpvx::gdrive {

using cloud::Account;
using cloud::AccountState;
using plugin::Json;

namespace {

using namespace std::chrono_literals;
using Outcome = sdk::Client::Outcome;

constexpr int kProtocol = 1;
constexpr int kMaxText = 512;  // bytes that can be typed in a form
constexpr auto kShowInterval = 100ms;
constexpr std::string_view kNoClient = "Import an OAuth client first: the steps are in Settings › Plugins › Google Drive.";

[[nodiscard]] std::unexpected<plugin::Error> refuse(std::string text) { return plugin::fail(plugin::ErrorCode::Internal, text, text); }
[[nodiscard]] Outcome nothing() { return Json("null"); }
[[nodiscard]] Outcome open_page(std::string url) { return proto::encode(proto::CommandRunResult{std::move(url)}); }

template <class T>
[[nodiscard]] Outcome encoded(const plugin::Result<T>& r) {
    Outcome out;
    if (!r) out = std::unexpected(r.error());
    else if constexpr (std::is_void_v<T>) out = nothing();
    else out = proto::encode(*r);
    return out;
}

// Of a command: what its button or menu entry says it is about.
struct Args {
    std::string account, client, id, file, step;
};

class Plugin {
public:
    Plugin(sdk::Transport& transport, const Options& options)
        : options_(options)
        , mpvx_(transport, {.on_request = [this](plugin::Request r) { request(std::move(r)); },
                            .on_notification = [this](const plugin::Notification& n) { notification(n); },
                            .on_cancel = [this](const plugin::RequestId& id) { cancel(id); }}) {}
    Plugin(const Plugin&) = delete;
    Plugin& operator=(const Plugin&) = delete;

    void run() {
        mpvx_.run();
        // From here on, every question to mpvx fails at once.
        quitting_ = true;
        {
            std::lock_guard lock(mu_);
            for (const auto& [id, flag] : running_) *flag = true;
        }
        answers_.stop();
        commands_.stop();
        lists_.stop();
        if (parts_) parts_->saving.stop();
    }

private:
    using Cancel = const std::atomic<bool>&;
    using Work = std::function<Outcome(Cancel)>;

    // What exists once mpvx has said where the plugin's folders are.
    struct Parts {
        Parts(Plugin& p, const proto::InitializeParams& i)
            : accounts({p.mpvx_, p.options_, i.paths.state, p.quitting_, [&p] { p.show_soon(); }, [&p] { p.connected(); }})
            , library({p.mpvx_, accounts, i.paths.cache, [this](const std::string& file, const std::string& link) { streams.saw_thumbnail(file, link); }},
                      i.folders.value_or(std::vector<std::string>()))
            , streams(accounts, library)
            , saving({p.mpvx_, accounts, p.options_, i.paths.state, i.paths.cache, [&p] { return p.settings(); }, [&p] { p.show_soon(); },
                      [&p](const std::string& account, const std::string& file) {
                          p.lists_.post([&p, account, file] { p.parts_->library.uploaded(account, file); });
                      }}) {}
        AccountService accounts;
        Library library;
        Streams streams;
        Saving saving;
    };

    // --- Messages, on the thread of run() ---

    void request(plugin::Request r) {
        if (r.method == "initialize") return initialize(r);
        if (r.method == "ping") return mpvx_.reply(r.id, nothing());
        if (r.method == "shutdown") {
            mpvx_.reply(r.id, nothing());
            return mpvx_.stop();
        }
        if (!parts_) return mpvx_.reply(r.id, plugin::fail(plugin::ErrorCode::NotNow, "not initialized"));
        if (r.method == "command.run") return with<proto::CommandRunParams>(commands_, r, [this](const auto& p, Cancel c) { return command(p, c); });
        if (r.method == "library.sync") return sync(r);
        Streams& s = parts_->streams;
        if (r.method == "source.open") return with<proto::OpenSourceParams>(answers_, r, [&s](const auto& p, Cancel c) { return encoded(s.open(p.uri, c)); });
        if (r.method == "source.renew") return with<proto::RenewParams>(answers_, r, [&s](const auto& p, Cancel) { return encoded(s.renew(p)); });
        if (r.method == "source.thumbnail") return with<proto::ThumbnailParams>(answers_, r, [&s](const auto& p, Cancel c) { return encoded(s.thumbnail(p, c)); });
        if (r.method == "source.sidecars") return with<proto::SidecarsParams>(answers_, r, [&s](const auto& p, Cancel c) { return encoded(s.sidecars(p.uri, c)); });
        if (r.method == "source.resolve_link") return with<proto::ResolveLinkParams>(answers_, r, [&s](const auto& p, Cancel) { return encoded(s.resolve(p.url)); });
        if (r.method == "source.browse") return with<proto::BrowseParams>(answers_, r, [&s](const auto& p, Cancel) { return encoded(s.browse(p)); });
        if (r.method == "source.create_folder") return with<proto::CreateFolderParams>(answers_, r, [&s](const auto& p, Cancel) { return encoded(s.create_folder(p)); });
        mpvx_.reply(r.id, plugin::fail(plugin::ErrorCode::MethodNotFound, "unknown method"));
    }

    void notification(const plugin::Notification& n) {
        if (!parts_) return;
        if (n.method == "library.folders") {
            if (auto f = proto::decode<proto::FoldersParams>(n.params)) {
                lists_.post([this, folders = std::move(f->folders)] { parts_->library.set_folders(folders); });
            }
            return;
        }
        if (n.method != "settings.changed") return;
        const auto p = proto::decode<proto::SettingsChangedParams>(n.params);
        if (!p) return;
        {
            std::lock_guard lock(mu_);
            settings_ = read_settings(p->values.str);
        }
        commands_.post([this] {
            parts_->saving.find_tools();
            parts_->saving.poke();
        });
    }

    void cancel(const plugin::RequestId& id) {
        std::lock_guard lock(mu_);
        if (const auto it = running_.find(id); it != running_.end()) *it->second = true;
    }

    // Does the work on another thread, and answers with its result.
    template <class P, class F>
    void with(Pool& pool, const plugin::Request& r, F work) {
        auto p = proto::decode<P>(r.params);
        if (!p) return mpvx_.reply(r.id, std::unexpected(p.error()));
        const auto flag = std::make_shared<std::atomic<bool>>(false);
        {
            std::lock_guard lock(mu_);
            running_.emplace(r.id, flag);
        }
        pool.post([this, id = r.id, p = std::move(*p), work = std::move(work), flag] {
            const Outcome o = *flag ? Outcome(plugin::fail(plugin::ErrorCode::Cancelled, "cancelled")) : work(p, *flag);
            {
                std::lock_guard lock(mu_);
                running_.erase(id);
            }
            mpvx_.reply(id, o);
        });
    }

    void initialize(const plugin::Request& r) {
        const auto p = proto::decode<proto::InitializeParams>(r.params);
        if (!p) return mpvx_.reply(r.id, std::unexpected(p.error()));
        if (parts_) return mpvx_.reply(r.id, plugin::fail(plugin::ErrorCode::NotNow, "initialized already"));
        settings_ = read_settings(p->settings.str);
        parts_ = std::make_unique<Parts>(*this, *p);
        mpvx_.reply(r.id, proto::encode(proto::InitializeResult{kProtocol, std::vector<std::string>{"ping"}}));
        show_soon();
        lists_.post([this] {
            for (const Account& a : parts_->accounts.accounts()) check(a.id);
            check_again();
        });
        commands_.post([this] {  // yt-dlp takes a second, and transfers need to know about it
            parts_->saving.find_tools();
            parts_->saving.start();
        });
    }

    void sync(const plugin::Request& r) {
        auto p = proto::decode<proto::SyncParams>(r.params);
        if (!p) return mpvx_.reply(r.id, std::unexpected(p.error()));
        parts_->library.asked_for(p->space);
        mpvx_.reply(r.id, nothing());
        lists_.post([this, p = std::move(*p)] { parts_->library.sync(p.space, p.cursor); });
    }

    // --- What mpvx shows ---

    [[nodiscard]] Settings settings() {
        std::lock_guard lock(mu_);
        return settings_;
    }

    void show_soon() {
        if (showing_.exchange(true)) return;
        answers_.post([this] {
            showing_ = false;
            const AccountService& a = parts_->accounts;
            parts_->library.describe();
            Json page = proto::encode(make_page({a.accounts(), a.clients(), a.target(), parts_->saving.tools(), parts_->saving.other_window()}));
            std::lock_guard lock(mu_);
            if (page == page_) return;
            page_ = std::move(page);
            mpvx_.send("ui.page", page_, {});
        }, kShowInterval);
    }

    void toast(const std::string& text) { tell(mpvx_, "ui.toast", proto::ToastParams{plugin::truncate_chars(text, 200)}); }

    // --- Accounts ---

    void connected() {
        if (parts_) parts_->saving.poke();
    }

    void check(const std::string& account) {
        parts_->accounts.check(account);
        parts_->library.offer_mpvx_folder(account);
    }

    // Accounts that couldn't be reached come back by themselves. Only the user can sign in, perhaps in
    // another mpvx window, which then also adds the account's folder to the library.
    void check_again() {
        lists_.post([this] {
            parts_->accounts.look();
            const auto accounts = parts_->accounts.accounts();
            (void)parts_->accounts.checked_accounts();  // with the new ones
            for (const Account& a : accounts) {
                if (a.state == AccountState::Offline) check(a.id);
            }
            check_again();
        }, options_.recheck);
    }

    // --- Commands ---

    [[nodiscard]] Outcome command(const proto::CommandRunParams& p, Cancel cancel) {
        const std::string& c = p.command;
        const Args args = cloud::json::read<Args>(p.args.str).value_or(Args());
        AccountService& accounts = parts_->accounts;
        Saving& saving = parts_->saving;
        if (c == "save-current") return encoded(saving.save_playing(cancel));
        if (c == "save-link") return encoded(saving.save_address(cancel));
        if (c == "open-in-drive") return open_in_drive(p.context);
        if (c == "open-file") return cloud::is_drive_id(args.file) ? open_page(std::format("https://drive.google.com/file/d/{}/view", args.file)) : Outcome(refuse("This file isn't known."));
        if (c == "open-step") {
            std::string url = setup_page(args.step.size() == 1 ? args.step.front() - '0' : 0);
            return url.empty() ? Outcome(refuse("This page isn't known.")) : open_page(std::move(url));
        }
        if (c == "play-anyway") {
            parts_->streams.allow(args.file);
            return nothing();
        }
        if (c == "add-folder") return add_folder();
        if (c == "import-client") return import_client();
        if (c == "enter-client") return enter_client();
        if (c == "rename-client") return rename_client(args.client);
        if (c == "remove-client") {
            const auto r = accounts.remove_client(args.client);
            return r ? nothing() : Outcome(std::unexpected(to_mpvx(r.error())));
        }
        if (c == "sign-in") return sign_in();
        if (c == "reconnect") return reconnect(args.account);
        if (c == "allow-anywhere") return allow_anywhere(args.account);
        if (c == "remove-account") return remove_account(args.account);
        if (c == "use-account") {
            accounts.set_target({args.account, "", "mpvx"});
            return nothing();
        }
        if (c == "set-target") return set_target();
        if (c == "pause" || c == "resume" || c == "retry" || c == "cancel" || c == "remove") {
            saving.change(c, args.id.empty() ? p.context.job.value_or("") : args.id);
            return nothing();
        }
        return plugin::fail(plugin::ErrorCode::InvalidParams, "unknown command");
    }

    [[nodiscard]] static Outcome open_in_drive(const proto::CommandContext& c) {
        const auto a = parse_address(c.uri ? *c.uri : c.folder.value_or(""));
        if (!a) return refuse("This video isn't on Google Drive.");
        using enum Address::Kind;
        switch (a->kind) {
            case File: return open_page(std::format("https://drive.google.com/file/d/{}/view", a->id));
            case Folder:
            case SharedDrive: return open_page(std::format("https://drive.google.com/drive/folders/{}", a->id));
            case SharedWithMe: return open_page("https://drive.google.com/drive/shared-with-me");
            case MyDrive: break;
        }
        return open_page("https://drive.google.com/drive/my-drive");
    }

    [[nodiscard]] Outcome add_folder() {
        auto f = ask<proto::PickFolderResult>(mpvx_, "ui.pick_folder", proto::PickFolderParams{"Add a folder on Google Drive", "library", std::nullopt}, kForTheUser);
        if (!f) return std::unexpected(f.error());
        Address a{Address::Kind::Folder, f->space, f->folder};
        if (f->folder == kMyDrive) a = {Address::Kind::MyDrive, f->space, ""};
        else if (f->folder == kSharedWithMe) a = {Address::Kind::SharedWithMe, f->space, ""};
        else if (std::ranges::contains(parts_->library.known_drives(f->space), f->folder, &SharedDrive::id)) a.kind = Address::Kind::SharedDrive;
        const auto r = parts_->library.add(a);
        if (!r) return std::unexpected(to_mpvx(r.error()));
        toast(std::format("Added “{}” to your library.", plugin::truncate_chars(f->name, 100)));
        return nothing();
    }

    [[nodiscard]] Outcome store(const cloud::Result<cloud::ImportedClient>& c) {
        const auto r = c ? parts_->accounts.store_client(*c) : cloud::Result<void>(std::unexpected(c.error()));
        if (!r) return std::unexpected(to_mpvx(r.error()));
        toast(parts_->accounts.accounts().empty() ? "OAuth client added. Add your Google account to continue." : "OAuth client added.");
        return nothing();
    }

    [[nodiscard]] Outcome import_client() {
        const auto f = ask<proto::PickFileResult>(mpvx_, "ui.pick_file", proto::PickFileParams{"Import client_secret.json", std::vector<std::string>{"json"}}, kForTheUser);
        if (!f) return std::unexpected(f.error());
        return store(cloud::parse_client_secret_json(glz::read_base64(f->data)));
    }

    [[nodiscard]] static std::map<std::string, glz::raw_json> text_field(const std::string& key, const std::string& label, const std::string& value, const std::string& placeholder) {
        const auto raw = [](const auto& v) { return glz::raw_json(cloud::json::write(v)); };
        std::map<std::string, glz::raw_json> f{{"key", raw(key)}, {"kind", raw(std::string("text"))}, {"label", raw(label)}, {"default", raw(value)}, {"max_length", raw(kMaxText)}};
        if (!placeholder.empty()) f.emplace("placeholder", raw(placeholder));
        return f;
    }
    // The answer of a form that has only texts.
    [[nodiscard]] plugin::Result<std::map<std::string, std::string>> ask_texts(std::string title, const std::vector<std::map<std::string, glz::raw_json>>& fields, std::string submit) {
        const auto r = ask<proto::FormResult>(mpvx_, "ui.form", proto::FormParams{std::move(title), std::nullopt, glz::raw_json(cloud::json::write(fields)), std::move(submit)}, kForTheUser);
        if (!r) return std::unexpected(r.error());
        auto values = cloud::json::read<std::map<std::string, std::string>>(r->values.str);
        if (!values) return refuse("The answer can't be used.");
        return std::move(*values);
    }

    [[nodiscard]] Outcome enter_client() {
        auto v = ask_texts("OAuth client",
                           {text_field("client_id", "Client ID", "", "….apps.googleusercontent.com"), text_field("client_secret", "Client secret", "", ""), text_field("name", "Name", "", "Google Cloud project")}, "Add");
        if (!v) return std::unexpected(v.error());
        auto c = cloud::validate_manual_client((*v)["client_id"], (*v)["client_secret"]);
        if (c) c->project_id = (*v)["name"];
        return store(c);
    }

    [[nodiscard]] Outcome rename_client(const std::string& id) {
        const auto clients = parts_->accounts.clients();
        const auto it = std::ranges::find(clients, id, &cloud::OAuthClient::id);
        if (it == clients.end()) return refuse("This client doesn't exist any more.");
        auto v = ask_texts("Rename the OAuth client", {text_field("name", "Name", label_text(it->label, 100, ""), "Google Cloud project")}, "Rename");
        if (!v) return std::unexpected(v.error());
        if (const std::string& name = (*v)["name"]; !name.empty()) parts_->accounts.rename_client(id, plugin::truncate_chars(name, 100));
        return nothing();
    }

    // With the account's folder in the library, the first time.
    [[nodiscard]] Outcome sign_in_with(const std::string& client, const std::optional<std::string>& account, cloud::ScopeSet scopes) {
        const auto r = parts_->accounts.sign_in(client, account, scopes);
        if (!r) return std::unexpected(to_mpvx(r.error()));
        parts_->library.describe();
        parts_->library.offer_mpvx_folder(r->id);
        toast(std::format("Connected {}.", r->email));
        return nothing();
    }

    [[nodiscard]] Outcome sign_in() {
        const auto clients = parts_->accounts.clients();
        if (clients.empty()) return refuse(std::string(kNoClient));
        std::string client = clients.front().id;
        if (clients.size() > 1) {
            struct Choice {
                std::string value, label;
            };
            std::vector<Choice> options;
            for (const auto& c : clients) {
                if (options.size() < 32) options.push_back({c.id, label_text(c.label, 60, c.id)});
            }
            auto field = text_field("client", "OAuth client", client, "");
            field["kind"] = glz::raw_json(R"("choice")");
            field["options"] = glz::raw_json(cloud::json::write(options));
            field.erase("placeholder");
            field.erase("max_length");
            auto v = ask_texts("Add a Google account", {field}, "Continue");
            if (!v) return std::unexpected(v.error());
            client = (*v)["client"];
        }
        return sign_in_with(client, std::nullopt, cloud::ScopeSet::ReadAndAppFiles);
    }

    [[nodiscard]] Outcome reconnect(const std::string& id) {
        const auto accounts = parts_->accounts.accounts();
        auto a = std::ranges::find(accounts, id, &Account::id);
        if (id.empty()) a = std::ranges::find(accounts, AccountState::NeedsSignIn, &Account::state);
        if (a == accounts.end()) return sign_in();
        // A keyring that was locked may be open now.
        if (!parts_->accounts.api(a->id)) {
            check(a->id);
            if (const auto now = parts_->accounts.account(a->id); now && now->state == AccountState::Connected) return nothing();
        }
        return sign_in_with(a->client, a->id, a->scopes);
    }

    [[nodiscard]] Outcome allow_anywhere(const std::string& id) {
        const auto a = parts_->accounts.account(id);
        if (!a) return refuse("This account isn't connected any more.");
        const auto yes = ask<proto::ConfirmResult>(mpvx_, "ui.confirm",
                                                   proto::ConfirmParams{"Allow saving to any folder?",
                                                                        "mpvx can save only into folders that it has made. To save anywhere, Google has to give it access to your whole Drive, "
                                                                        "which includes changing and deleting files. mpvx doesn't do either.",
                                                                        "Continue in the browser", std::nullopt},
                                                   kForTheUser);
        if (!yes) return std::unexpected(yes.error());
        return yes->confirmed ? sign_in_with(a->client, a->id, cloud::ScopeSet::Full) : nothing();
    }

    [[nodiscard]] Outcome remove_account(const std::string& id) {
        const auto a = parts_->accounts.account(id);
        if (!a) return nothing();
        const bool busy = parts_->saving.has_transfers(id);
        const auto yes = ask<proto::ConfirmResult>(mpvx_, "ui.confirm",
                                                   proto::ConfirmParams{std::format("Remove {}?", a->email),
                                                                        std::format("Its folders leave your library{}. Nothing on Google Drive is changed.", busy ? ", and its transfers are cancelled" : ""), "Remove", true},
                                                   kForTheUser);
        if (!yes) return std::unexpected(yes.error());
        if (!yes->confirmed) return nothing();
        parts_->saving.cancel_all(id);
        parts_->accounts.remove(id);
        parts_->library.forget(id);
        toast(std::format("Removed {}.", a->email));
        return nothing();
    }

    [[nodiscard]] Outcome set_target() {
        const auto now = parts_->accounts.target();
        auto f = ask<proto::PickFolderResult>(mpvx_, "ui.pick_folder", proto::PickFolderParams{"Default folder for saved videos", "save", now ? std::optional(now->account) : std::nullopt}, kForTheUser);
        if (!f) return std::unexpected(f.error());
        parts_->accounts.set_target({f->space, f->folder == kMpvxFolder ? std::string() : f->folder, f->name});
        return nothing();
    }

    const Options options_;
    std::atomic<bool> quitting_{false};
    std::mutex mu_;  // of the next three
    Settings settings_;
    Json page_;      // the last one that mpvx got
    std::map<plugin::RequestId, std::shared_ptr<std::atomic<bool>>> running_;
    std::atomic<bool> showing_{false};
    sdk::Client mpvx_;
    std::unique_ptr<Parts> parts_;
    // Last: their work uses the rest.
    Pool answers_{4};   // to what mpvx waits for
    Pool commands_{4};  // which may wait for the user
    Pool lists_{1};     // accounts and lists of files, in this order
};

} // namespace

int run(sdk::Transport& mpvx, const Options& options) {
    Plugin(mpvx, options).run();
    return 0;
}

} // namespace mpvx::gdrive
