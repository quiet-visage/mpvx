#include "cloud/accounts.hpp"

#include "cloud/json.hpp"
#include "cloud/wire/oauth.hpp"
#include "sdk/files.hpp"
#include "sdk/http.hpp"

#include <algorithm>
#include <format>
#include <utility>

namespace mpvx::cloud {

namespace wire {
struct ClientRecord {
    std::string id;
    std::string client_id;
    std::string label;
};
struct AccountRecord {
    std::string id;
    std::string client;
    std::string email;
    std::optional<std::string> display_name;
    std::optional<std::string> photo_url;
    std::string scopes{"read"};  // "read" (drive.readonly + drive.file) | "full"
    bool can_read{false};
    bool can_write{false};
    std::optional<std::string> mpvx_folder_id;
    std::optional<std::vector<std::string>> app_folders;
    std::optional<bool> library_setup_done;
    int64_t added_at{0};
    int64_t last_used_at{0};
};
struct TargetRecord {
    std::string account;
    std::string folder_id;
    std::string folder_name;
};
struct AccountsFile {
    int64_t version{1};
    std::vector<ClientRecord> clients;
    std::vector<AccountRecord> accounts;
    std::optional<TargetRecord> default_target;
};
} // namespace wire

namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

bool valid_client_id(std::string_view id) {
    constexpr std::string_view kSuffix = ".apps.googleusercontent.com";
    if (!id.ends_with(kSuffix) || id.size() == kSuffix.size() || id.size() > 256) return false;
    return std::ranges::all_of(id, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_';
    });
}

bool has_control_chars(std::string_view s) {
    return std::ranges::any_of(s, [](char ch) {
        const auto c = static_cast<unsigned char>(ch);
        return c < 0x20 || c == 0x7f;
    });
}

} // namespace

Result<ImportedClient> validate_manual_client(std::string_view client_id, std::string_view secret) {
    client_id = trim(client_id);
    secret = trim(secret);
    if (!valid_client_id(client_id)) {
        return fail(ErrorCode::Invalid, "The client ID must end with .apps.googleusercontent.com.");
    }
    if (secret.empty() || secret.size() > 512 || has_control_chars(secret)) {
        return fail(ErrorCode::Invalid, "Enter the client secret from Google Cloud.");
    }
    return ImportedClient{std::string(client_id), std::string(secret), {}};
}

Result<ImportedClient> parse_client_secret_json(std::string_view json) {
    auto f = json::read<wire::ClientSecretFile>(json);
    if (!f) return fail(ErrorCode::Invalid, "This isn't a client_secret.json file from Google Cloud.");
    if (!f->installed) {
        if (f->web) {
            return fail(ErrorCode::Invalid,
                        "This is a Web application client. Create a Desktop app client instead.");
        }
        return fail(ErrorCode::Invalid, "This isn't a client_secret.json file from Google Cloud.");
    }
    auto r = validate_manual_client(f->installed->client_id, f->installed->client_secret);
    if (!r) return std::unexpected(std::move(r.error()));
    r->project_id = f->installed->project_id.value_or("");
    return std::move(*r);
}

OAuthClient* Registry::client(std::string_view id) {
    for (auto& c : clients) {
        if (c.id == id) return &c;
    }
    return nullptr;
}

OAuthClient* Registry::client_by_client_id(std::string_view client_id) {
    for (auto& c : clients) {
        if (c.client_id == client_id) return &c;
    }
    return nullptr;
}

Account* Registry::account(std::string_view id) {
    for (auto& a : accounts) {
        if (a.id == id) return &a;
    }
    return nullptr;
}

std::string Registry::next_client_slug() const {
    for (int i = 1;; ++i) {
        std::string slug = std::format("c{}", i);
        if (std::ranges::none_of(clients, [&](const OAuthClient& c) { return c.id == slug; })) return slug;
    }
}

int Registry::accounts_using(std::string_view client) const {
    return static_cast<int>(std::ranges::count_if(accounts, [&](const Account& a) { return a.client == client; }));
}

namespace {

[[nodiscard]] std::optional<Registry> parsed(std::string_view json) {
    auto f = json::read<wire::AccountsFile>(json);
    if (!f) return std::nullopt;
    Registry r;
    for (auto& c : f->clients) {
        if (c.id.empty() || !valid_client_id(c.client_id)) continue;
        r.clients.push_back({std::move(c.id), std::move(c.client_id), std::move(c.label)});
    }
    for (auto& a : f->accounts) {
        if (!is_drive_id(a.id) || !r.client(a.client)) continue;
        Account acc;
        acc.id = std::move(a.id);
        acc.client = std::move(a.client);
        acc.email = std::move(a.email);
        acc.display_name = a.display_name.value_or("");
        acc.photo_url = a.photo_url.value_or("");
        acc.scopes = a.scopes == "full" ? ScopeSet::Full : ScopeSet::ReadAndAppFiles;
        acc.can_read = a.can_read;
        acc.can_write = a.can_write;
        acc.mpvx_folder_id = a.mpvx_folder_id.value_or("");
        acc.library_setup_done = a.library_setup_done.value_or(false);
        if (a.app_folders) {
            for (auto& folder_id : *a.app_folders) {
                if (is_drive_id(folder_id)) acc.app_folders.push_back(std::move(folder_id));
            }
        }
        acc.added_at = a.added_at;
        acc.last_used_at = a.last_used_at;
        acc.state = AccountState::NeedsSignIn;
        r.accounts.push_back(std::move(acc));
    }
    if (f->default_target && r.account(f->default_target->account)) {
        r.default_target = SaveTarget{f->default_target->account, f->default_target->folder_id,
                                      f->default_target->folder_name};
    }
    return r;
}

} // namespace

Registry parse_registry(std::string_view json) { return parsed(json).value_or(Registry{}); }

std::string serialize_registry(const Registry& r) {
    wire::AccountsFile f;
    for (const auto& c : r.clients) f.clients.push_back({c.id, c.client_id, c.label});
    for (const auto& a : r.accounts) {
        wire::AccountRecord rec;
        rec.id = a.id;
        rec.client = a.client;
        rec.email = a.email;
        if (!a.display_name.empty()) rec.display_name = a.display_name;
        if (!a.photo_url.empty()) rec.photo_url = a.photo_url;
        rec.scopes = a.scopes == ScopeSet::Full ? "full" : "read";
        rec.can_read = a.can_read;
        rec.can_write = a.can_write;
        if (!a.mpvx_folder_id.empty()) rec.mpvx_folder_id = a.mpvx_folder_id;
        if (!a.app_folders.empty()) rec.app_folders = a.app_folders;
        if (a.library_setup_done) rec.library_setup_done = true;
        rec.added_at = a.added_at;
        rec.last_used_at = a.last_used_at;
        f.accounts.push_back(std::move(rec));
    }
    if (r.default_target) {
        f.default_target = wire::TargetRecord{r.default_target->account, r.default_target->folder_id,
                                              r.default_target->folder_name};
    }
    return json::write(f);
}

std::optional<Registry> read_registry(const std::filesystem::path& file) {
    const auto text = sdk::read_file(file);
    return text ? parsed(*text) : std::nullopt;
}

Registry load_registry(const std::filesystem::path& file) { return read_registry(file).value_or(Registry{}); }

RegistryNews take_over(Registry& mine, Registry theirs) {
    RegistryNews news;
    const std::string before = serialize_registry(mine);
    const auto google_client = [](Registry& r, const Account& a) {
        const auto* const c = r.client(a.client);
        return c ? c->client_id : std::string();
    };
    for (Account& a : theirs.accounts) {
        const Account* const here = mine.account(a.id);
        if (!here) {
            a.state = AccountState::Refreshing;
            news.added.push_back(a.id);
            continue;
        }
        const bool same_access = a.scopes == here->scopes && a.can_read == here->can_read && a.can_write == here->can_write &&
                                 google_client(theirs, a) == google_client(mine, *here);
        // It has been used there since it stopped working here.
        const bool works_there = here->state == AccountState::NeedsSignIn && a.last_used_at > here->last_used_at;
        const bool renewed = here->state != AccountState::Removing && (!same_access || works_there);
        if (renewed) news.renewed.push_back(a.id);
        a.state = renewed ? AccountState::Refreshing : here->state;
        a.status_message = renewed ? std::string() : here->status_message;
        a.avatar_path = here->avatar_path;
        a.quota_limit = here->quota_limit;
        a.quota_usage = here->quota_usage;
        if (!here->email.empty()) a.email = here->email;
        if (!here->display_name.empty()) a.display_name = here->display_name;
        a.last_used_at = std::max(a.last_used_at, here->last_used_at);
    }
    for (const Account& a : mine.accounts) {
        if (!theirs.account(a.id)) news.removed.push_back(a.id);
    }
    mine = std::move(theirs);
    news.any = !news.renewed.empty() || serialize_registry(mine) != before;
    return news;
}

RegistryNews RegistryFile::change(std::mutex& mutex, Registry& registry, const std::function<void(Registry&)>& edit) {
    RegistryNews news;
    std::lock_guard one(one_);
    std::error_code ec;
    std::filesystem::create_directories(file_.parent_path(), ec);
    const sdk::FolderLock others(file_.parent_path());
    auto theirs = unsaved_ ? std::nullopt : read_registry(file_);
    std::string data;
    {
        std::lock_guard lock(mutex);
        if (theirs) news = take_over(registry, std::move(*theirs));
        if (!edit) return news;
        edit(registry);
        data = serialize_registry(registry);
    }
    unsaved_ = !sdk::write_private_file(file_, data);
    if (unsaved_) sdk::debug_log("cloud-accounts.json can't be written");
    return news;
}

std::string_view state_label(AccountState s) noexcept {
    switch (s) {
        case AccountState::Connected: return "Connected";
        case AccountState::Refreshing: return "Connected";
        case AccountState::Offline: return "Offline";
        case AccountState::NeedsSignIn: return "Needs sign-in";
        case AccountState::Removing: return "Removing";
    }
    return "";
}

} // namespace mpvx::cloud
