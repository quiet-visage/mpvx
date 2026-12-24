#include "gdrive/account_service.hpp"

#include "cloud/oauth.hpp"
#include "cloud/token_provider.hpp"
#include "gdrive/calls.hpp"
#include "sdk/files.hpp"
#include "sdk/wire/account.hpp"
#include "sdk/wire/lifecycle.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <utility>

namespace mpvx::gdrive {

using cloud::Account;
using cloud::AccountState;
using cloud::Error;
using cloud::ErrorCode;
using cloud::fail;
using cloud::Result;

namespace {

constexpr auto kSignIn = std::chrono::minutes(6);   // mpvx gives up after 5
constexpr auto kKeyring = std::chrono::minutes(3);  // mpvx gives up after 2
constexpr std::string_view kClientGone = "Your OAuth client was deleted or its secret changed.";

[[nodiscard]] std::int64_t now_s() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

[[nodiscard]] std::string refresh_key(std::string_view account) { return std::format("refresh.{}", account); }
[[nodiscard]] std::string client_key(std::string_view client_id) { return std::format("client.{}", client_id); }

void use_quota(Account& a, const cloud::wire::About& about) {
    if (!about.storageQuota) return;
    a.quota_limit = about.storageQuota->limit ? cloud::parse_u64(*about.storageQuota->limit).value_or(0) : 0;
    a.quota_usage = about.storageQuota->usage ? cloud::parse_u64(*about.storageQuota->usage).value_or(0) : 0;
}

} // namespace

AccountService::AccountService(Deps deps)
    : d_(std::move(deps)), registry_(cloud::load_registry(d_.state_dir / "cloud-accounts.json")), file_(d_.state_dir / "cloud-accounts.json") {
    for (Account& a : registry_.accounts) a.state = AccountState::Refreshing;  // until check()
}

std::vector<Account> AccountService::accounts() const {
    std::lock_guard lock(mu_);
    return registry_.accounts;
}
std::vector<cloud::OAuthClient> AccountService::clients() const {
    std::lock_guard lock(mu_);
    return registry_.clients;
}
std::optional<Account> AccountService::account(std::string_view id) const {
    std::lock_guard lock(mu_);
    const auto it = std::ranges::find(registry_.accounts, id, &Account::id);
    return it == registry_.accounts.end() ? std::nullopt : std::optional(*it);
}
std::optional<cloud::SaveTarget> AccountService::target() const {
    std::lock_guard lock(mu_);
    return registry_.default_target;
}
std::shared_ptr<cloud::DriveApi> AccountService::api(std::string_view account) const {
    std::lock_guard lock(mu_);
    const auto it = apis_.find(account);
    return it == apis_.end() ? nullptr : it->second;
}

void AccountService::change(const std::function<void(cloud::Registry&)>& edit) {
    const cloud::RegistryNews news = file_.change(mu_, registry_, edit);
    if (!news.any) return;
    {
        std::lock_guard lock(mu_);
        for (const auto* const ids : {&news.removed, &news.renewed}) {
            for (const std::string& id : *ids) apis_.erase(id);
        }
    }
    d_.changed();
}

// --- Passwords ------------------------------------------------------------------------------------

Result<std::string> AccountService::secret(const std::string& key) const {
    Result<std::string> out;
    auto r = ask<proto::SecretGetResult>(d_.mpvx, "secrets.get", proto::SecretKeyParams{key}, kKeyring);
    if (r) out = std::move(r->value);
    else out = std::unexpected(from_mpvx(r.error(), "Your saved passwords can't be read."));
    return out;
}

Result<void> AccountService::keep_secret(const std::string& key, const std::string& value) const {
    Result<void> out;
    if (const auto r = ask<void>(d_.mpvx, "secrets.set", proto::SecretSetParams{key, value}, kKeyring); !r) {
        out = std::unexpected(from_mpvx(r.error(), "The password can't be saved."));
    }
    return out;
}

void AccountService::forget_secret(const std::string& key) const { (void)ask<void>(d_.mpvx, "secrets.delete", proto::SecretKeyParams{key}, kKeyring); }

// --- State ----------------------------------------------------------------------------------------

void AccountService::set_state(const std::string& account, AccountState s, std::string message) {
    {
        std::lock_guard lock(mu_);
        Account* const a = registry_.account(account);
        if (!a || a->state == AccountState::Removing || (a->state == s && a->status_message == message)) return;
        a->state = s;
        a->status_message = std::move(message);
    }
    d_.changed();
    if (s == AccountState::Connected) d_.connected();
}

void AccountService::note(const std::string& account, const Error& e) {
    switch (e.code) {
        case ErrorCode::NeedsSignIn: return set_state(account, AccountState::NeedsSignIn, "Google asked mpvx to sign in again.");
        case ErrorCode::InvalidClient: {
            // Of every account that uses it.
            const auto one = this->account(account);
            for (const Account& a : accounts()) {
                if (one && a.client == one->client) set_state(a.id, AccountState::NeedsSignIn, std::string(kClientGone));
            }
            return;
        }
        case ErrorCode::Network:
        case ErrorCode::Timeout: return set_state(account, AccountState::Offline, "You're offline.");
        case ErrorCode::RateLimited: return set_state(account, AccountState::Offline, e.message);
        case ErrorCode::Unsupported: return set_state(account, AccountState::NeedsSignIn, e.message);  // no password
        case ErrorCode::Http:
            if (e.http_status >= 500) set_state(account, AccountState::Offline, "Google Drive has a problem at the moment.");
            return;
        case ErrorCode::DownloadQuota:
        case ErrorCode::AbusiveFile:
        case ErrorCode::NotFound:
        case ErrorCode::FileChanged:
        case ErrorCode::StorageFull:
        case ErrorCode::Cancelled:
        case ErrorCode::Parse:
        case ErrorCode::Invalid:
        case ErrorCode::Process:
        case ErrorCode::DiskFull:
        case ErrorCode::Refused: return;  // of one file, or of one request
    }
}

void AccountService::trouble(const std::string& id, std::string message) {
    if (const auto a = account(id); a && a->state == AccountState::Connected) set_state(id, AccountState::Offline, std::move(message));
}

// The client's secret is read once and kept in memory, so a keyring that is locked later doesn't
// end the connection.
std::shared_ptr<cloud::TokenProvider> AccountService::tokens(const std::string& account, const std::string& client_id, std::string refresh_token) {
    auto out = std::make_shared<cloud::TokenProvider>(
        // One refresh at a time, so `client_secret` needs no lock.
        [this, client_id, refresh_token = std::move(refresh_token), client_secret = std::string()]() mutable -> Result<std::pair<std::string, std::int64_t>> {
            const auto read = [&]() -> Result<void> {
                auto s = secret(client_key(client_id));
                if (!s && s.error().code == ErrorCode::NotFound) return fail(ErrorCode::InvalidClient, std::string(kClientGone));
                if (!s) return std::unexpected(s.error());
                client_secret = std::move(*s);
                return {};
            };
            const std::string before = client_secret;
            if (before.empty()) {
                if (auto ok = read(); !ok) return std::unexpected(ok.error());
            }
            auto t = cloud::oauth::refresh(d_.options.endpoints, client_id, client_secret, refresh_token);
            if (!t && t.error().code == ErrorCode::InvalidClient && !before.empty() && read() && client_secret != before) {
                t = cloud::oauth::refresh(d_.options.endpoints, client_id, client_secret, refresh_token);  // imported again
            }
            if (!t) return std::unexpected(t.error());
            return std::pair{t->access_token, t->expires_in};
        },
        cloud::TokenProvider::Clock{}, d_.options.backoff_scale);
    out->on_refresh_result = [this, account](const std::optional<Error>& e) {
        if (e) note(account, *e);
        else set_state(account, AccountState::Connected);
    };
    return out;
}

void AccountService::connect(const std::string& account, std::shared_ptr<cloud::TokenProvider> t) {
    auto api = std::make_shared<cloud::DriveApi>(d_.options.endpoints, std::move(t), d_.options.backoff_scale, &d_.quitting);
    std::lock_guard lock(mu_);
    apis_[account] = std::move(api);
}

std::unique_lock<std::mutex> AccountService::only_check(const std::string& id) {
    std::mutex* one = nullptr;
    {
        std::lock_guard lock(mu_);
        one = &checks_[id];
    }
    return std::unique_lock(*one);
}

void AccountService::check(const std::string& id) {
    const auto one = only_check(id);
    check_now(id);
}

std::vector<Account> AccountService::checked_accounts() {
    const auto unchecked = [&](const std::string& id) {
        const auto a = account(id);
        return a && a->state == AccountState::Refreshing;
    };
    for (const Account& a : accounts()) {
        if (!unchecked(a.id)) continue;
        const auto one = only_check(a.id);  // the check at the start may be about to end
        if (unchecked(a.id)) check_now(a.id);
    }
    return accounts();
}

// Null if there is none: the account's state says why.
std::shared_ptr<cloud::DriveApi> AccountService::connection(const std::string& id) {
    auto out = api(id);
    if (out) return out;
    std::lock_guard one(connecting_);
    out = api(id);  // made meanwhile
    const auto a = account(id);
    if (out || !a || a->state == AccountState::Removing) return out;
    std::string client_id;
    {
        std::lock_guard lock(mu_);
        if (const auto* c = registry_.client(a->client)) client_id = c->client_id;
    }
    if (client_id.empty()) {
        set_state(id, AccountState::NeedsSignIn, std::string(kClientGone));
        return out;
    }
    auto token = secret(refresh_key(id));
    if (!token) {
        set_state(id, AccountState::NeedsSignIn, token.error().code == ErrorCode::NotFound ? "Sign in to connect this account." : token.error().message);
        return out;
    }
    connect(id, tokens(id, client_id, std::move(*token)));
    out = api(id);
    return out;
}

std::shared_ptr<cloud::DriveApi> AccountService::first_api(const std::string& id) {
    const auto a = account(id);
    return a && a->state == AccountState::Refreshing ? connection(id) : api(id);
}

void AccountService::check_now(const std::string& id) {
    const auto drive = connection(id);
    if (!drive) return;
    const auto about = drive->about();
    if (!about) return note(id, about.error());
    bool other = false;
    {
        std::lock_guard lock(mu_);
        if (Account* const x = registry_.account(id)) {
            const Account before = *x;
            if (about->user.emailAddress) x->email = *about->user.emailAddress;
            if (about->user.displayName) x->display_name = *about->user.displayName;
            use_quota(*x, *about);
            other = before.email != x->email || before.display_name != x->display_name || before.quota_usage != x->quota_usage || before.quota_limit != x->quota_limit;
        }
    }
    set_state(id, AccountState::Connected);
    if (other) d_.changed();
}

// --- Signing in -----------------------------------------------------------------------------------

Result<Account> AccountService::sign_in(const std::string& client, const std::optional<std::string>& reconnect, cloud::ScopeSet scopes) {
    std::string client_id, login_hint;
    {
        std::lock_guard lock(mu_);
        const auto* const c = registry_.client(client);
        if (!c) return fail(ErrorCode::Invalid, "Import an OAuth client first.");
        client_id = c->client_id;
        if (const Account* const a = reconnect ? registry_.account(*reconnect) : nullptr) login_hint = a->email;
    }
    const auto client_secret = secret(client_key(client_id));
    if (!client_secret && client_secret.error().code == ErrorCode::NotFound) {
        return fail(ErrorCode::InvalidClient, "The client secret is missing. Import client_secret.json again.");
    }
    if (!client_secret) return std::unexpected(client_secret.error());

    const auto session = ask<proto::AuthBeginResult>(d_.mpvx, "auth.begin", proto::Empty{});
    if (!session) return std::unexpected(from_mpvx(session.error(), "Another sign-in is running."));
    const std::string verifier = cloud::oauth::make_verifier();
    const std::string url = cloud::oauth::authorization_url(
        d_.options.endpoints, {client_id, session->redirect_uri, scopes, cloud::oauth::challenge_s256(verifier), cloud::oauth::random_token(32), login_hint});
    auto redirect = ask<proto::AuthOpenResult>(d_.mpvx, "auth.open", proto::AuthOpenParams{session->session, url}, kSignIn);
    if (!redirect) return std::unexpected(from_mpvx(redirect.error(), "The sign-in wasn't completed."));
    if (const std::string refusal = redirect->params["error"]; !refusal.empty()) {
        std::string why = std::format("Sign-in failed ({}).", refusal);
        if (refusal == "admin_policy_enforced") {
            why = "Your organization blocks apps it hasn't approved. Create an OAuth client in a Cloud project owned by your organization, then add this "
                  "account with that client.";
        } else if (refusal == "access_denied") {
            why = "Google refused the sign-in. If this is a Workspace account, your organization may block apps it hasn't approved: use an OAuth client "
                  "from a Cloud project it owns.";
        }
        return fail(ErrorCode::Invalid, std::move(why), 0, refusal);
    }
    auto t = cloud::oauth::exchange_code(d_.options.endpoints, client_id, *client_secret, redirect->params["code"], verifier, session->redirect_uri);
    if (!t) return std::unexpected(t.error());
    const auto granted = cloud::oauth::parse_scopes(t->scope);
    if (!granted.read && !granted.write) {
        (void)cloud::oauth::revoke(d_.options.endpoints, t->refresh_token.empty() ? t->access_token : t->refresh_token);
        return fail(ErrorCode::Invalid, "mpvx needs at least read access to your Drive.");
    }
    if (t->refresh_token.empty()) return fail(ErrorCode::Invalid, "Google did not let mpvx stay signed in. Try again.");

    // Whose account it is.
    const auto once = std::make_shared<cloud::TokenProvider>([] { return Result<std::pair<std::string, std::int64_t>>(fail(ErrorCode::NeedsSignIn, "")); });
    once->set_token(t->access_token, t->expires_in);
    const auto about = cloud::DriveApi(d_.options.endpoints, once, d_.options.backoff_scale, &d_.quitting).about();
    if (!about) return std::unexpected(about.error());
    const std::string id = about->user.permissionId;
    if (!cloud::is_drive_id(id)) return fail(ErrorCode::Parse, "Google sent an unexpected account ID.");
    if (auto kept = keep_secret(refresh_key(id), t->refresh_token); !kept) return std::unexpected(kept.error());

    std::optional<Account> out;
    change([&](cloud::Registry& r) {
        const auto* const c = r.client_by_client_id(client_id);
        if (!c) return;
        Account* a = r.account(id);
        if (!a) {  // otherwise the same account again: it keeps its folders
            a = &r.accounts.emplace_back();
            a->id = id;
            a->added_at = now_s();
        }
        a->client = c->id;
        a->email = about->user.emailAddress.value_or("");
        a->display_name = about->user.displayName.value_or("");
        a->scopes = granted.full ? cloud::ScopeSet::Full : cloud::ScopeSet::ReadAndAppFiles;
        a->can_read = granted.read;
        a->can_write = granted.write;
        a->state = AccountState::Connected;
        a->status_message.clear();
        a->last_used_at = now_s();
        use_quota(*a, *about);
        if (!r.default_target && a->can_write) r.default_target = cloud::SaveTarget{id, "", "mpvx"};
        out = *a;
    });
    if (!out) {
        (void)cloud::oauth::revoke(d_.options.endpoints, t->refresh_token);
        forget_secret(refresh_key(id));
        return fail(ErrorCode::Invalid, "This OAuth client was removed meanwhile, in another mpvx window.");
    }
    auto fresh = tokens(id, client_id, t->refresh_token);
    fresh->set_token(t->access_token, t->expires_in);
    connect(id, std::move(fresh));
    d_.changed();
    d_.connected();
    return *out;
}

void AccountService::remove(const std::string& id) {
    set_state(id, AccountState::Removing);
    if (const auto t = secret(refresh_key(id))) (void)cloud::oauth::revoke(d_.options.endpoints, *t);
    forget_secret(refresh_key(id));
    {
        std::lock_guard lock(mu_);
        apis_.erase(id);
    }
    change([&](cloud::Registry& r) {
        std::erase_if(r.accounts, [&](const Account& a) { return a.id == id; });
        if (r.default_target && r.default_target->account == id) r.default_target.reset();
    });
    d_.changed();
}

// --- OAuth clients --------------------------------------------------------------------------------

Result<void> AccountService::store_client(const cloud::ImportedClient& c) {
    if (auto kept = keep_secret(client_key(c.client_id), c.client_secret); !kept) return kept;
    change([&](cloud::Registry& r) {
        if (!r.client_by_client_id(c.client_id)) {  // otherwise only its secret is new
            r.clients.push_back({r.next_client_slug(), c.client_id, c.project_id.empty() ? "Google Cloud project" : c.project_id});
        }
    });
    d_.changed();
    return {};
}

void AccountService::rename_client(std::string_view id, std::string label) {
    change([&](cloud::Registry& r) {
        if (auto* const c = r.client(id)) c->label = std::move(label);
    });
    d_.changed();
}

Result<void> AccountService::remove_client(const std::string& id) {
    std::string client_id;
    bool used = false;
    change([&](cloud::Registry& r) {
        used = r.accounts_using(id) > 0;
        const auto* const c = r.client(id);
        if (used || !c) return;
        client_id = c->client_id;
        std::erase_if(r.clients, [&](const cloud::OAuthClient& x) { return x.id == id; });
    });
    if (used) return fail(ErrorCode::Invalid, "Remove the accounts that use this client first.");
    if (client_id.empty()) return {};
    forget_secret(client_key(client_id));
    d_.changed();
    return {};
}

// --- Saving ---------------------------------------------------------------------------------------

void AccountService::set_target(cloud::SaveTarget t) {
    change([&](cloud::Registry& r) { r.default_target = std::move(t); });
    d_.changed();
}

Result<std::string> AccountService::mpvx_folder(const std::string& id) {
    std::lock_guard one(folder_);  // not two of them
    const auto known = [&] { return account(id).value_or(Account{}).mpvx_folder_id; };
    if (known().empty()) look();  // another window may have made it
    if (auto folder = known(); !folder.empty()) return folder;
    const auto drive = api(id);
    if (!drive) return fail(ErrorCode::NeedsSignIn, "This account needs to sign in again.");
    // mpvx made it, so mpvx may always save into it, whatever else it may do (§7.8).
    auto f = drive->create_folder("mpvx", "root");
    if (!f) return std::unexpected(f.error());
    std::string out = f->id;
    change([&](cloud::Registry& r) {
        Account* const a = r.account(id);
        if (!a) return;
        a->app_folders.push_back(f->id);
        if (a->mpvx_folder_id.empty()) a->mpvx_folder_id = f->id;
        out = a->mpvx_folder_id;
    });
    return out;
}

void AccountService::made_folder(const std::string& id, const std::string& folder) {
    change([&](cloud::Registry& r) {
        if (Account* const a = r.account(id)) a->app_folders.push_back(folder);
    });
}

void AccountService::library_offered(const std::string& id) {
    change([&](cloud::Registry& r) {
        if (Account* const a = r.account(id)) a->library_setup_done = true;
    });
}

void AccountService::used(const std::string& id) {
    std::lock_guard lock(mu_);
    if (Account* const a = registry_.account(id)) a->last_used_at = now_s();
}

} // namespace mpvx::gdrive
