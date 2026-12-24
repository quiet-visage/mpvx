#include "gdrive/streams.hpp"

#include "cloud/http.hpp"
#include "cloud/json.hpp"
#include "cloud/links.hpp"
#include "gdrive/calls.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <map>
#include <utility>

namespace mpvx::gdrive {

using cloud::Account;
using cloud::AccountState;
using cloud::ErrorCode;
using cloud::fail;
using cloud::Result;

namespace {

using namespace std::chrono_literals;

constexpr long kOpenTimeout = 8'000;  // mpvx waits 10 s
constexpr std::string_view kFoldersOnly = "mimeType = 'application/vnd.google-apps.folder' and trashed = false";

[[nodiscard]] plugin::ErrorAction action(std::string label, std::string command, std::map<std::string, std::string> args) {
    return {std::move(label), std::move(command), cloud::json::write(args)};
}
[[nodiscard]] std::unexpected<plugin::Error> refuse(plugin::ErrorCode code, std::string text) { return plugin::fail(code, text, text); }

// With a button that helps, if there is one.
[[nodiscard]] std::unexpected<plugin::Error> problem(const cloud::Error& e, const std::optional<Account>& a, const std::string& file) {
    plugin::Error out = to_mpvx(e);
    if (a && (e.code == ErrorCode::NeedsSignIn || e.code == ErrorCode::InvalidClient || e.code == ErrorCode::Unsupported)) {
        out.user_message = std::format("{} needs to sign in again.", a->email);
        out.action = action("Reconnect", "reconnect", {{"account", a->id}});
    } else if (e.code == ErrorCode::AbusiveFile) {
        out.action = action("Play anyway", "play-anyway", {{"file", file}});
    } else if (a && e.code == ErrorCode::NotFound) {
        out.user_message = std::format("This file is no longer available to {}.", a->email);
    }
    return std::unexpected(std::move(out));
}

[[nodiscard]] std::string base_name(std::string_view name) { return std::string(name.substr(0, name.rfind('.'))); }

} // namespace

void Streams::allow(const std::string& file) {
    std::lock_guard lock(mu_);
    allowed_.insert(file);
}
void Streams::saw_thumbnail(const std::string& file, const std::string& link) {
    std::lock_guard lock(mu_);
    thumbnails_.put(file, link);
}

// --- Playing --------------------------------------------------------------------------------------

Result<proto::HttpSource> Streams::media(cloud::DriveApi& api, const std::string& file) {
    Result<proto::HttpSource> out;
    const auto token = api.tokens().access_token();
    if (!token) {
        out = std::unexpected(token.error());
        return out;
    }
    out->url = std::format("{}/files/{}?alt=media&supportsAllDrives=true", api.endpoints().api, file);
    {
        std::lock_guard lock(mu_);
        if (allowed_.contains(file)) out->url += "&acknowledgeAbuse=true";
    }
    out->headers = {{"Authorization", "Bearer " + *token}};
    out->expires_in_s = static_cast<double>(api.tokens().valid_for().count());
    return out;
}

plugin::Result<proto::OpenSourceResult> Streams::open(const std::string& uri, Cancel cancel) {
    const auto at = parse_address(uri);
    if (!at || at->kind != Address::Kind::File) return refuse(plugin::ErrorCode::InvalidParams, "This isn't the address of a file on Google Drive.");
    const auto api = accounts_.first_api(at->account);
    const auto a = accounts_.account(at->account);
    if (!a) {
        plugin::Error e = plugin::fail(plugin::ErrorCode::NotFound, "no such account", "Connect this Google account to play the video.").error();
        e.action = action("Add account…", "sign-in", {});
        return std::unexpected(std::move(e));
    }
    if (!api || a->state == AccountState::NeedsSignIn) return problem({ErrorCode::NeedsSignIn, ""}, a, at->id);

    cloud::HttpRequest q;
    q.url = std::format("{}/files/{}?supportsAllDrives=true&fields={}", api->endpoints().api, at->id, cloud::url_escape("id,name,size,mimeType"));
    q.timeout_ms = kOpenTimeout;
    q.cancel = &cancel;
    const auto r = api->call(std::move(q), /*auth=*/true, /*retry_transient=*/false);  // there is no time for another try
    Result<cloud::wire::File> f = fail(ErrorCode::Cancelled, "Cancelled.");
    if (!r) f = std::unexpected(r.error());
    else if (r->status != 200) f = std::unexpected(cloud::api_error_from(*r));
    else f = cloud::json::read<cloud::wire::File>(r->body);
    if (!f) {
        accounts_.note(a->id, f.error());
        return problem(f.error(), a, at->id);
    }
    const auto size = f->size ? cloud::parse_u64(*f->size) : std::nullopt;
    if (!size || *size == 0) return refuse(plugin::ErrorCode::Internal, "This Drive file can't be played.");
    auto http = media(*api, at->id);
    if (!http) return problem(http.error(), a, at->id);
    accounts_.used(a->id);
    return proto::OpenSourceResult{f->name.value_or(""), *size, std::move(*http)};
}

plugin::Result<proto::RenewResult> Streams::renew(const proto::RenewParams& p) {
    const auto at = parse_address(p.uri);
    const auto api = at ? accounts_.first_api(at->account) : nullptr;  // the plugin may have started again while the video plays
    const auto a = at ? accounts_.account(at->account) : std::nullopt;
    if (!api || !a) return problem({ErrorCode::NeedsSignIn, "Sign in to play this video."}, a, "");
    bool new_key_refused = false;
    {
        std::lock_guard lock(mu_);
        if (p.attempt <= 1) renewed_.erase(p.uri);  // something was loaded since then
        new_key_refused = p.status == 401 && renewed_.contains(p.uri);
    }
    proto::RenewResult out;
    if (p.status != 0) {  // otherwise the token only ends soon
        cloud::HttpResponse refused;
        refused.status = p.status;
        refused.body = p.body;
        const cloud::Error e = cloud::api_error_from(refused);
        if (e.code == ErrorCode::RateLimited) {
            const std::int64_t wait = 1000 * (std::int64_t{1} << std::clamp(p.attempt - 1, 0, 4));
            out.retry_after_ms = std::max(wait, p.retry_after_s.value_or(0) * 1000);
            return out;
        }
        // If Google refuses even a key that was made for this, it is about the account. Without a new one, for example
        // because the connection was lost for a moment, a second 401 says nothing.
        if (p.status != 401 || new_key_refused) {
            accounts_.note(a->id, e);
            return problem(e, a, at->id);
        }
        api->tokens().invalidate();
    }
    auto http = media(*api, at->id);
    if (http) {
        out.http = std::move(*http);
        if (p.status == 401) {
            std::lock_guard lock(mu_);
            renewed_.insert(p.uri);
        }
    } else if (http.error().code == ErrorCode::Network || http.error().code == ErrorCode::Timeout) {
        out.retry_after_ms = 2000;  // mpvx gives up by itself
    } else {
        return problem(http.error(), a, at->id);
    }
    return out;
}

plugin::Result<proto::ThumbnailResult> Streams::thumbnail(const proto::ThumbnailParams& p, Cancel cancel) {
    plugin::Result<proto::ThumbnailResult> out;
    const auto at = parse_address(p.uri);
    const auto api = at && at->kind == Address::Kind::File ? accounts_.api(at->account) : nullptr;
    if (!api) return out;
    std::optional<std::string> link;
    {
        std::lock_guard lock(mu_);
        link = thumbnails_.find_fresh(at->id);
    }
    if (!link) {
        cloud::HttpRequest q;
        q.url = std::format("{}/files/{}?supportsAllDrives=true&fields=id,thumbnailLink", api->endpoints().api, at->id);
        q.timeout_ms = 4'000;
        q.cancel = &cancel;
        const auto r = api->call(std::move(q), /*auth=*/true, /*retry_transient=*/false);
        const auto f = r && r->status == 200 ? cloud::json::read<cloud::wire::File>(r->body) : fail(ErrorCode::NotFound, "");
        link = f ? f->thumbnailLink.value_or("") : std::string();
        if (f) saw_thumbnail(at->id, *link);
    }
    if (link->empty()) return out;
    const auto token = api->tokens().access_token();
    if (!token) return out;
    out->http.emplace();
    out->http->url = cloud::thumbnail_at_size(*link, static_cast<std::uint32_t>(std::max(p.max_dim, 0)));
    out->http->headers = {{"Authorization", "Bearer " + *token}};
    return out;
}

plugin::Result<proto::SidecarsResult> Streams::sidecars(const std::string& uri, Cancel cancel) {
    plugin::Result<proto::SidecarsResult> out;
    const auto at = parse_address(uri);
    const auto api = at && at->kind == Address::Kind::File ? accounts_.api(at->account) : nullptr;
    if (!api) return out;
    const auto f = api->get_file(at->id, "name,parents");
    if (!f || !f->name || !f->parents || f->parents->empty() || cancel) return out;
    cloud::ListQuery q;
    q.q = std::format("'{}' in parents and trashed=false", f->parents->front());
    q.fields = "files(id,name,mimeType)";
    const auto list = api->list(q);
    if (!list) return out;
    const std::string base = base_name(*f->name);
    for (const auto& x : list->files) {
        if (!x.name || !x.name->starts_with(base) || cloud::classify(*x.name, x.mimeType.value_or("")) != cloud::NodeKind::Subtitle) continue;
        if (out->files.size() == 50) break;
        out->files.push_back({format_address({Address::Kind::File, at->account, x.id}), *x.name, "subtitle"});
    }
    return out;
}

plugin::Result<proto::ResolveLinkResult> Streams::resolve(const std::string& url) {
    const auto link = cloud::parse_drive_link(url);
    if (!link) return refuse(plugin::ErrorCode::NotFound, "This isn't a link to a file or folder on Google Drive.");
    auto accounts = accounts_.accounts();
    if (accounts.empty()) {
        plugin::Error e = plugin::fail(plugin::ErrorCode::NotFound, "no account", "Connect a Google account to open links to Google Drive.").error();
        e.action = action("Add account…", "sign-in", {});
        return std::unexpected(std::move(e));
    }
    std::ranges::sort(accounts, std::ranges::greater{}, &Account::last_used_at);
    for (const Account& a : accounts) {
        const auto api = accounts_.first_api(a.id);
        if (!api) continue;
        const auto f = api->get_file(link->id, "id,name,mimeType,driveId");
        if (!f) continue;
        const bool folder = link->folder || f->mimeType == cloud::kFolderMime;
        if (folder) {
            if (const auto root = api->get_file("root", "id"); root && root->id == link->id) {
                return proto::ResolveLinkResult{format_address({Address::Kind::MyDrive, a.id, ""}), "folder", f->name};
            }
            library_.saw_folder(a.id, link->id, {f->name.value_or(""), f->driveId.value_or("")});
        }
        return proto::ResolveLinkResult{format_address({folder ? Address::Kind::Folder : Address::Kind::File, a.id, link->id}), folder ? "folder" : "file", f->name};
    }
    return refuse(plugin::ErrorCode::NotFound, "None of your connected accounts can open this file.");
}

// --- Choosing a folder ----------------------------------------------------------------------------

plugin::Result<proto::BrowseResult> Streams::places(const std::string& purpose) {
    proto::BrowseResult out;
    const bool save = purpose == "save";
    bool any = false;
    for (const Account& a : accounts_.checked_accounts()) {
        if (a.state != AccountState::Connected || (save && !a.can_write)) continue;
        any = true;
        const auto place = [&](std::string_view folder, std::string name, bool selectable) { out.entries.push_back({a.id, std::string(folder), std::move(name), selectable, a.email}); };
        // Without access to everything, mpvx can only save into folders that it has made.
        const bool all = !save || a.scopes == cloud::ScopeSet::Full;
        if (save) place(kMpvxFolder, "mpvx", true);
        if (!save && !a.can_read) {
            if (!a.mpvx_folder_id.empty()) place(a.mpvx_folder_id, "mpvx", true);
            continue;
        }
        place(kMyDrive, "My Drive", all);
        if (!save) place(kSharedWithMe, "Shared with me", true);
        const auto drives = library_.shared_drives(a.id);
        if (!drives) continue;
        for (const SharedDrive& d : *drives) {
            if (out.entries.size() < 200) place(d.id, d.name, all);
        }
    }
    if (!any) return refuse(plugin::ErrorCode::Unavailable, save ? "Connect an account that can save to Drive first." : "Connect a Google account first.");
    return out;
}

plugin::Result<proto::BrowseResult> Streams::browse(const proto::BrowseParams& p) {
    if (!p.space) return places(p.purpose);
    const auto a = accounts_.account(*p.space);
    const auto api = accounts_.api(*p.space);
    if (!a || !api) return refuse(plugin::ErrorCode::Unavailable, "Sign in to browse this Drive.");
    proto::BrowseResult out;
    const bool save = p.purpose == "save";
    const auto writable = [&](std::string_view id) { return a->scopes == cloud::ScopeSet::Full || std::ranges::contains(a->app_folders, id); };
    std::string folder = p.folder.value_or(std::string(kMyDrive));
    if (folder == kMpvxFolder) {
        folder = a->mpvx_folder_id;
        out.can_create = true;
        if (folder.empty()) return out;
    }
    cloud::ListQuery q;
    q.fields = "nextPageToken,files(id,name,driveId)";
    q.order_by = "name";
    q.page_size = 200;
    q.page_token = p.cursor.value_or("");
    if (folder == kSharedWithMe) {
        q.q = std::format("sharedWithMe and {}", kFoldersOnly);
    } else if (folder == kMyDrive || cloud::is_drive_id(folder)) {
        q.q = std::format("'{}' in parents and {}", folder, kFoldersOnly);
        const auto drives = library_.known_drives(a->id);
        if (std::ranges::contains(drives, folder, &SharedDrive::id)) {
            q.corpora = "drive";
            q.drive_id = folder;
        }
    } else {
        return refuse(plugin::ErrorCode::InvalidParams, "This folder doesn't exist.");
    }
    const auto page = api->list(q);
    if (!page) {
        accounts_.note(a->id, page.error());
        return std::unexpected(to_mpvx(page.error()));
    }
    for (const auto& f : page->files) {
        if (!f.name) continue;
        library_.saw_folder(a->id, f.id, {*f.name, f.driveId.value_or("")});
        out.entries.push_back({a->id, f.id, *f.name, !save || writable(f.id), std::nullopt});
    }
    if (page->nextPageToken) out.cursor = *page->nextPageToken;
    // Google lets mpvx make folders in its own ones, and at the top.
    out.can_create = out.can_create || (save && (writable(folder) || folder == kMyDrive));
    return out;
}

plugin::Result<proto::BrowseEntry> Streams::create_folder(const proto::CreateFolderParams& p) {
    const auto api = accounts_.api(p.space);
    if (!api) return refuse(plugin::ErrorCode::Unavailable, "Sign in first.");
    std::string name;
    std::ranges::copy_if(p.name, std::back_inserter(name), [](char c) { return static_cast<unsigned char>(c) >= 0x20 && c != 0x7f; });
    name = plugin::truncate_chars(name, 200);
    if (name.empty()) return refuse(plugin::ErrorCode::InvalidParams, "Enter a folder name.");
    std::string parent = p.folder;
    if (parent == kMpvxFolder) {
        auto made = accounts_.mpvx_folder(p.space);
        if (!made) return std::unexpected(to_mpvx(made.error()));
        parent = std::move(*made);
    }
    if (parent != kMyDrive && !cloud::is_drive_id(parent)) return refuse(plugin::ErrorCode::InvalidParams, "This folder doesn't exist.");
    const auto f = api->create_folder(name, parent);
    if (!f) return std::unexpected(to_mpvx(f.error()));
    accounts_.made_folder(p.space, f->id);
    library_.saw_folder(p.space, f->id, {name, ""});
    return proto::BrowseEntry{p.space, f->id, f->name.value_or(name), true, std::nullopt};
}

} // namespace mpvx::gdrive
