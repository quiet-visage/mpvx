#include "gdrive/library.hpp"

#include "cloud/json.hpp"
#include "gdrive/calls.hpp"
#include "sdk/files.hpp"
#include "sdk/http.hpp"

#include <algorithm>
#include <condition_variable>
#include <format>
#include <future>
#include <iterator>
#include <memory>

namespace mpvx::gdrive {

using cloud::Account;
using cloud::AccountState;
using cloud::Corpus;
using cloud::ErrorCode;
using cloud::fail;
using cloud::IndexNode;
using cloud::Result;

// What the plugin keeps of an account between two sessions. If it is lost, everything is listed again.
namespace files {
struct Folder {
    std::string id, name, drive;
};
struct Drive {
    std::string id, name;
};
struct SpaceFile {
    int version{1};
    std::string root_id;
    std::vector<std::string> folders;
    std::vector<Drive> drives;
    std::vector<Folder> known;
};
} // namespace files

namespace {

constexpr std::size_t kPageChanges = 1000;          // of one library.page
constexpr std::size_t kPageBytes = std::size_t{2} << 20;
constexpr int kUnanswered = 2;                      // pages
constexpr auto kPageAnswer = std::chrono::minutes(1);
constexpr std::size_t kMaxRoots = 256;              // in one source.roots
constexpr std::size_t kMaxParents = 32;
constexpr std::size_t kMaxDepth = 8;

[[nodiscard]] Corpus corpus_of(std::string_view drive) { return drive.empty() ? Corpus("user") : std::format("drive:{}", drive); }

[[nodiscard]] std::string_view kind_name(cloud::NodeKind k) {
    switch (k) {
        case cloud::NodeKind::Folder: return "folder";
        case cloud::NodeKind::Video: return "video";
        case cloud::NodeKind::Subtitle: return "subtitle";
        case cloud::NodeKind::Image: return "image";
        case cloud::NodeKind::Shortcut: break;
    }
    return "";
}

[[nodiscard]] proto::NodeWire folder_node(std::string_view id, std::string_view name) {
    proto::NodeWire n;
    n.id = id;
    n.name = name;
    n.kind = "folder";
    return n;
}

// nullopt: a shortcut to something that isn't shown.
[[nodiscard]] std::optional<proto::NodeWire> to_wire(const IndexNode& n, std::vector<std::string> parents) {
    std::optional<proto::NodeWire> out;
    auto kind = std::optional(n.kind);
    if (n.kind == cloud::NodeKind::Shortcut) kind = cloud::classify(n.name, n.target_mime);
    if (!kind || *kind == cloud::NodeKind::Shortcut) return out;
    out.emplace();
    out->id = n.id;
    out->name = n.name;
    out->kind = kind_name(*kind);
    if (!parents.empty()) out->parents = std::move(parents);
    if (!n.target.empty()) out->target = n.target;
    if (!n.md5.empty()) out->tag = n.md5;
    if (n.size > 0) out->size = n.size;
    if (n.mtime_ns > 0) out->mtime_ms = n.mtime_ns / 1'000'000;
    if (n.hint && n.hint->duration_sec > 0) out->duration = n.hint->duration_sec;
    if (n.hint && n.hint->width > 0) {
        out->width = n.hint->width;
        out->height = n.hint->height;
    }
    if (!n.thumb.empty()) out->thumb = true;
    return out;
}

// This list only; the others are fine.
[[nodiscard]] bool only_this_list(const cloud::Error& e) { return e.code == ErrorCode::NotFound || (e.code == ErrorCode::Http && e.http_status == 403); }

} // namespace

// --- Pages ----------------------------------------------------------------------------------------

// Sends library.page, and waits if two are unanswered.
class Library::Pages {
public:
    Pages(sdk::Client& mpvx, std::string space) : mpvx_(mpvx), space_(std::move(space)) {}

    // mpvx builds a new list, and shows the old one until the last page.
    void start_again() {
        drop();
        reset_ = true;
    }
    void add(proto::NodeWire n) {
        if (removed_.contains(n.id)) flush();  // in a page, what is removed comes first
        bytes_ += n.name.size() + 200 + (n.parents ? n.parents->size() * 40 : 0);
        upsert_.push_back(std::move(n));
        if (upsert_.size() + removed_.size() >= kPageChanges || bytes_ >= kPageBytes) flush();
    }
    void remove(std::string id) {
        if (std::ranges::contains(upsert_, id, &proto::NodeWire::id)) flush();
        removed_.insert(std::move(id));
        if (upsert_.size() + removed_.size() >= kPageChanges) flush();
    }
    void flush() {
        if (!reset_ && upsert_.empty() && removed_.empty()) return;
        send(std::nullopt, false);
    }
    // The last page. False if mpvx didn't take all of them.
    [[nodiscard]] bool finish(std::optional<std::string> cursor) {
        send(std::move(cursor), true);
        std::unique_lock lock(state_->mu);
        return state_->cv.wait_for(lock, kPageAnswer, [&] { return state_->waiting == 0; }) && !state_->refused;
    }
    [[nodiscard]] bool refused() const {
        std::lock_guard lock(state_->mu);
        return state_->refused;
    }

private:
    struct State {  // the answers may come when nobody waits any more
        std::mutex mu;
        std::condition_variable cv;
        int waiting{0};
        bool refused{false};
    };
    void drop() {
        upsert_.clear();
        removed_.clear();
        bytes_ = 0;
    }
    void send(std::optional<std::string> cursor, bool done) {
        {
            std::unique_lock lock(state_->mu);
            if (!state_->cv.wait_for(lock, kPageAnswer, [&] { return state_->waiting < kUnanswered; })) state_->refused = true;
            if (state_->refused) return;
            ++state_->waiting;
        }
        proto::PageParams p;
        p.space = space_;
        if (std::exchange(reset_, false)) p.reset = true;
        p.upsert = std::move(upsert_);
        p.remove.emplace(removed_.begin(), removed_.end());
        p.cursor = std::move(cursor);
        p.done = done;
        drop();
        mpvx_.send("library.page", proto::encode(p), [state = state_](const sdk::Client::Outcome& o) {
            std::lock_guard lock(state->mu);
            --state->waiting;
            if (!o) {
                state->refused = true;
                sdk::debug_log("library.page: " + o.error().message);
            }
            state->cv.notify_all();
        });
    }

    sdk::Client& mpvx_;
    const std::string space_;
    const std::shared_ptr<State> state_ = std::make_shared<State>();
    bool reset_{false};
    std::vector<proto::NodeWire> upsert_;
    std::set<std::string> removed_;
    std::size_t bytes_{0};
};

// --- What is known --------------------------------------------------------------------------------

Library::Library(Deps deps, std::vector<std::string> folders) : d_(std::move(deps)), folders_(std::make_move_iterator(folders.begin()), std::make_move_iterator(folders.end())) {}

Library::Space& Library::space_locked(const std::string& account) {
    const auto it = spaces_.find(account);
    if (it != spaces_.end()) return it->second;
    Space& s = spaces_[account];
    const auto text = sdk::read_file(d_.cache_dir / (account + ".json"));
    const auto f = text ? cloud::json::read<files::SpaceFile>(*text) : fail(ErrorCode::NotFound, "");
    if (!f || f->version != 1) return s;
    s.root_id = f->root_id;
    s.folders.insert(f->folders.begin(), f->folders.end());
    for (const files::Drive& x : f->drives) s.drives.emplace(x.id, x.name);
    for (const files::Folder& x : f->known) s.known.emplace(x.id, KnownFolder{x.name, x.drive});
    return s;
}

void Library::save(const std::string& account) {
    files::SpaceFile f;
    {
        std::lock_guard lock(mu_);
        const Space& s = space_locked(account);
        f.root_id = s.root_id;
        f.folders.assign(s.folders.begin(), s.folders.end());
        for (const auto& [id, name] : s.drives) f.drives.push_back({id, name});
        for (const auto& [id, k] : s.known) f.known.push_back({id, k.name, k.drive});
    }
    if (!sdk::write_private_file(d_.cache_dir / (account + ".json"), cloud::json::write(f))) sdk::debug_log("the list of folders can't be written");
}

Result<std::vector<SharedDrive>> Library::shared_drives(const std::string& account) {
    Result<std::vector<SharedDrive>> out;
    const auto api = d_.accounts.api(account);
    if (!api) return out;
    std::string token;
    do {
        auto page = api->drives(token);
        if (!page) {
            out = std::unexpected(page.error());
            return out;
        }
        for (auto& x : page->drives) out->push_back({std::move(x.id), std::move(x.name).value_or("Shared drive")});
        token = page->nextPageToken.value_or("");
    } while (!token.empty());
    bool other = false;
    {
        std::lock_guard lock(mu_);
        Space& s = space_locked(account);
        const auto before = std::exchange(s.drives, {});
        for (const SharedDrive& x : *out) s.drives.emplace(x.id, x.name);
        other = before != s.drives;
    }
    if (other) {
        save(account);
        describe();
    }
    return out;
}

std::vector<SharedDrive> Library::known_drives(const std::string& account) {
    std::vector<SharedDrive> out;
    std::lock_guard lock(mu_);
    for (const auto& [id, name] : space_locked(account).drives) out.push_back({id, name});
    return out;
}

void Library::saw_folder(const std::string& account, const std::string& id, KnownFolder f) {
    std::lock_guard lock(mu_);
    space_locked(account).known.insert_or_assign(id, std::move(f));
}

// Names, and in which shared drive a folder is, of what the user has in the library.
void Library::learn(const std::string& account, cloud::DriveApi& api) {
    std::vector<std::string> folders;
    bool drives = false;
    {
        std::lock_guard lock(mu_);
        const Space& s = space_locked(account);
        for (const std::string& uri : folders_) {
            const auto a = parse_address(uri);
            if (!a || a->account != account) continue;
            if (a->kind == Address::Kind::Folder && !s.known.contains(a->id)) folders.push_back(a->id);
            if (a->kind == Address::Kind::SharedDrive && !s.drives.contains(a->id)) drives = true;
        }
    }
    if (drives) (void)shared_drives(account);
    for (const std::string& id : folders) {
        const auto f = api.get_file(id, "id,name,driveId");
        if (f && f->name) saw_folder(account, id, {*f->name, f->driveId.value_or("")});
    }
    if (folders.empty()) return;
    save(account);
    describe();
}

// --- The folders ----------------------------------------------------------------------------------

std::string Library::name_locked(const Address& a, const Account* account) {
    using enum Address::Kind;
    const Space& s = space_locked(a.account);
    std::string out;
    if (a.kind == MyDrive) {
        out = "My Drive";
    } else if (a.kind == SharedWithMe) {
        out = "Shared with me";
    } else if (a.kind == SharedDrive) {
        const auto it = s.drives.find(a.id);
        out = it == s.drives.end() ? "Shared drive" : std::format("{} (Shared drive)", it->second);
    } else if (account && account->mpvx_folder_id == a.id) {
        out = "mpvx";
    } else {
        const auto it = s.known.find(a.id);
        out = it == s.known.end() || it->second.name.empty() ? "Google Drive folder" : it->second.name;
    }
    return out;
}

bool Library::gone_locked(const Address& a) {
    const Space& s = space_locked(a.account);
    const auto it = s.known.find(a.id);
    return s.gone.contains(corpus_of(a.kind == Address::Kind::SharedDrive ? a.id : it == s.known.end() ? std::string() : it->second.drive));
}

proto::RootsParams Library::roots(const std::vector<std::string>& add, const std::vector<std::string>& forget) {
    proto::RootsParams p;
    if (!forget.empty()) p.forget = forget;
    const auto accounts = d_.accounts.accounts();
    std::set<std::string> done;
    std::lock_guard lock(mu_);
    const auto one = [&](const Address& a) {
        std::string uri = format_address(a);
        if (a.kind == Address::Kind::File || p.roots.size() >= kMaxRoots || !done.insert(uri).second) return;
        const auto it = std::ranges::find(accounts, a.account, &Account::id);
        const Account* const account = it == accounts.end() ? nullptr : &*it;
        if (account && account->state == AccountState::Removing) return;
        proto::Root r;
        r.space = a.account;
        r.folder = folder_of(a);
        r.name = name_locked(a, account);
        if (std::ranges::contains(add, uri)) r.add = true;
        r.uri = std::move(uri);
        if (!account) {
            r.state = "missing";
            r.message = "This Google account isn't connected.";
            r.action = proto::Action{"Add account…", "sign-in", {}};
        } else {
            const AccountState state = account->can_read || account->can_write ? account->state : AccountState::NeedsSignIn;
            r.detail = account->email;
            r.state = state == AccountState::Connected ? "ready" : state == AccountState::Refreshing ? "connecting" : state == AccountState::Offline ? "offline" : "needs_sign_in";
            if (!account->status_message.empty()) r.message = account->status_message;
            if (state == AccountState::NeedsSignIn) {
                r.action = proto::Action{"Reconnect", "reconnect", glz::raw_json(std::format(R"({{"account":"{}"}})", account->id))};
            } else if (state == AccountState::Connected && gone_locked(a)) {
                r.state = "missing";
                r.message = "This account has no access to it any more.";
            }
        }
        p.roots.push_back(std::move(r));
    };
    // The user's own first, should there be too many.
    for (const std::string& uri : folders_) {
        if (const auto a = parse_address(uri)) one(*a);
    }
    for (const Account& a : accounts) {
        one({Address::Kind::MyDrive, a.id, ""});
        one({Address::Kind::SharedWithMe, a.id, ""});
        const auto drives = space_locked(a.id).drives;
        for (const auto& [id, name] : drives) one({Address::Kind::SharedDrive, a.id, id});
    }
    return p;
}

void Library::describe() {
    std::lock_guard one(sending_);
    tell(d_.mpvx, "source.roots", roots({}, {}));
}

// Waits for the answer without `sending_`, which other threads need.
plugin::Result<proto::RootsResult> Library::change(const std::vector<std::string>& add, const std::vector<std::string>& forget) {
    const auto answer = std::make_shared<std::promise<sdk::Client::Outcome>>();
    {
        std::lock_guard one(sending_);
        d_.mpvx.send("source.roots", proto::encode(roots(add, forget)), [answer](sdk::Client::Outcome o) { answer->set_value(std::move(o)); });
    }
    plugin::Result<proto::RootsResult> out;
    auto r = answer->get_future().get();  // always comes, at the latest when the connection ends
    if (r) out = proto::decode<proto::RootsResult>(*r);
    else out = std::unexpected(std::move(r).error());
    return out;
}

Result<void> Library::add(const Address& a) {
    Result<void> out;
    const std::string uri = format_address(a);
    {
        std::lock_guard lock(mu_);
        folders_.insert(uri);
    }
    save(a.account);  // its name
    const auto r = change({uri}, {});
    bool has_it = r.has_value();
    if (!r) {
        out = std::unexpected(from_mpvx(r.error(), "The folder couldn't be added."));
    } else if (const auto it = std::ranges::find(r->refused, uri, &proto::RefusedRoot::uri); it != r->refused.end()) {
        has_it = it->reason == "already_added";
        out = fail(ErrorCode::Invalid, has_it                  ? "This folder is in your library already."
                                       : it->reason == "limit" ? "Your library has as many folders as it can have. Remove one in Settings › Library."
                                                               : "The folder couldn't be added.");
    }
    if (!has_it) {
        std::lock_guard lock(mu_);
        folders_.erase(uri);
    }
    return out;
}

void Library::set_folders(const std::vector<std::string>& folders) {
    {
        std::lock_guard lock(mu_);
        folders_ = std::set<std::string>(folders.begin(), folders.end());
    }
    describe();
}

void Library::forget(const std::string& account) {
    std::vector<std::string> theirs;
    {
        std::lock_guard lock(mu_);
        for (const std::string& uri : folders_) {
            if (const auto a = parse_address(uri); a && a->account == account) theirs.push_back(uri);
        }
        for (const std::string& uri : theirs) folders_.erase(uri);
        spaces_.erase(account);
    }
    std::error_code ec;
    std::filesystem::remove(d_.cache_dir / (account + ".json"), ec);
    (void)change({}, theirs);
}

void Library::offer_mpvx_folder(const std::string& account) {
    const auto a = d_.accounts.account(account);
    // Making the folder needs write access.
    if (!a || a->library_setup_done || a->state != AccountState::Connected || !a->can_write) return;
    const auto folder = d_.accounts.mpvx_folder(account);
    if (!folder) {
        if (folder.error().code == ErrorCode::Http && folder.error().http_status == 403) d_.accounts.library_offered(account);  // it never will be allowed to
        return;
    }
    bool has_some = false;
    {
        std::lock_guard lock(mu_);
        has_some = std::ranges::any_of(folders_, [&](const std::string& uri) { return uri.starts_with(std::format("gdrive://{}/", account)); });
    }
    if (!has_some) (void)add({Address::Kind::Folder, account, *folder});
    d_.accounts.library_offered(account);
}

// --- The lists ------------------------------------------------------------------------------------

std::set<Corpus> Library::wanted(const std::string& account) {
    std::set<Corpus> out;
    std::lock_guard lock(mu_);
    const Space& s = space_locked(account);
    for (const std::string& uri : folders_) {
        const auto a = parse_address(uri);
        if (!a || a->account != account) continue;
        const auto known = s.known.find(a->id);
        out.insert(corpus_of(a->kind == Address::Kind::SharedDrive ? a->id : known == s.known.end() ? std::string() : known->second.drive));
    }
    if (out.empty()) out.insert(corpus_of(""));
    return out;
}

// Its folders, with mpvx's names for the two that Google has none for.
std::vector<std::string> Library::parents_of(const IndexNode& n, const Space& s) {
    std::vector<std::string> out;
    bool seen = false;
    for (const std::string& p : n.parents) {
        if (out.size() == kMaxParents) break;
        const bool top = p == s.root_id;
        seen = seen || top || s.folders.contains(p);
        out.push_back(top ? std::string(kMyDrive) : p);
    }
    // What others have shared comes without a folder, or with one that this account can't see.
    if (!seen && n.kind != cloud::NodeKind::Folder && n.drive_id.empty()) {
        if (out.size() == kMaxParents) out.pop_back();
        out.emplace_back(kSharedWithMe);
    }
    return out;
}

void Library::saw_name(const cloud::wire::File& folder, Space& s) {
    const auto it = s.known.find(folder.id);
    if (it != s.known.end() && folder.name && *folder.name != it->second.name) s.renamed.insert_or_assign(folder.id, *folder.name);
}

bool Library::add_file(const cloud::wire::File& f, const Space& s, Pages& out) const {
    const auto n = cloud::node_from_wire(f);
    if (n && !n->thumb.empty()) d_.saw_thumbnail(n->id, n->thumb);
    auto w = n ? to_wire(*n, parents_of(*n, s)) : std::nullopt;
    if (w) out.add(std::move(*w));
    return w.has_value();
}

// Returns the position from which the changes are listed next time.
Result<std::string> Library::list_all(cloud::DriveApi& api, const Corpus& c, Space& s, Pages& out) {
    const std::string drive = cloud::drive_of(c);
    auto token = api.start_page_token(drive);  // first, so that no change is missed meanwhile
    if (!token) return std::unexpected(token.error());
    if (drive.empty()) {
        const auto root = api.get_file("root", "id");
        // An account that lets mpvx see only what mpvx has made has no "My Drive" for it.
        if (!root && root.error().code != ErrorCode::NotFound) return std::unexpected(root.error());
        s.root_id = root ? root->id : std::string();
        out.add(folder_node(kMyDrive, "My Drive"));
        out.add(folder_node(kSharedWithMe, "Shared with me"));
    } else {
        const auto name = s.drives.find(drive);
        out.add(folder_node(drive, name == s.drives.end() ? "Shared drive" : name->second));
    }
    for (const bool folders : {true, false}) {
        auto q = cloud::listing_query(c, folders);
        do {
            const auto page = api.list(q);
            if (!page) return std::unexpected(page.error());
            if (folders) {
                for (const auto& f : page->files) {
                    s.folders.insert(f.id);
                    saw_name(f, s);
                }
            }
            for (const auto& f : page->files) (void)add_file(f, s, out);
            out.flush();  // on the first time, they appear as they come
            if (out.refused()) return fail(ErrorCode::Cancelled, "mpvx didn't take the list");
            q.page_token = page->nextPageToken.value_or("");
        } while (!q.page_token.empty());
    }
    return std::move(*token);
}

Result<std::string> Library::list_changes(cloud::DriveApi& api, const Corpus& c, std::string token, Space& s, Pages& out) {
    const std::string drive = cloud::drive_of(c);
    while (true) {
        const auto page = api.changes(token, drive);
        if (!page) return std::unexpected(page.error());
        const auto gone = [](const cloud::wire::Change& x) { return x.removed.value_or(false) || (x.file && x.file->trashed.value_or(false)); };
        const auto id_of = [](const cloud::wire::Change& x) { return x.fileId ? *x.fileId : x.file ? x.file->id : std::string(); };
        for (const auto& x : page->changes) {  // the folders first: where a file is shown depends on them
            if (gone(x)) {
                s.folders.erase(id_of(x));
            } else if (x.file && x.file->mimeType == cloud::kFolderMime) {
                s.folders.insert(x.file->id);
                saw_name(*x.file, s);
            }
        }
        for (const auto& x : page->changes) {
            const std::string id = id_of(x);
            if (!cloud::is_drive_id(id)) continue;
            if (gone(x)) out.remove(id);
            else if (x.file && (!drive.empty() || !x.file->driveId) && !add_file(*x.file, s, out)) out.remove(id);  // it may have been a video before
        }
        out.flush();
        if (out.refused()) return fail(ErrorCode::Cancelled, "mpvx didn't take the list");
        if (page->newStartPageToken) return *page->newStartPageToken;
        if (!page->nextPageToken) return token;
        token = *page->nextPageToken;
    }
}

void Library::asked_for(const std::string& account) {
    std::lock_guard lock(mu_);
    asked_.insert(account);
}

void Library::sync(const std::string& account, const std::optional<std::string>& cursor) {
    if (const auto a = d_.accounts.account(account); a && a->state != AccountState::Connected) d_.accounts.check(account);
    const auto a = d_.accounts.account(account);
    const auto api = d_.accounts.api(account);
    std::set<std::string> uploads;
    Space s;
    {
        std::lock_guard lock(mu_);
        asked_.erase(account);
        uploads = std::exchange(uploaded_[account], {});
        s = space_locked(account);
    }
    // mpvx ends a sync if no folder of the account is ready any more.
    if (!a || !api || a->state != AccountState::Connected) return describe();
    learn(account, *api);
    const auto lists = wanted(account);
    {
        std::lock_guard lock(mu_);
        s.drives = space_locked(account).drives;
    }

    using Positions = std::map<Corpus, std::string>;
    Positions before = cursor ? cloud::json::read<Positions>(*cursor).value_or(Positions()) : Positions();
    Positions after;
    Pages out(d_.mpvx, account);
    const auto everything = [&] {
        before.clear();
        after.clear();
        s.folders.clear();
        s.gone.clear();
        s.root_id.clear();
        out.start_again();
    };
    const bool dropped = std::ranges::any_of(before, [&](const auto& x) { return !lists.contains(x.first); });
    if (before.empty() || dropped || (s.root_id.empty() && a->can_read && before.contains("user"))) everything();
    s.gone.clear();
    std::optional<cloud::Error> failed;
    for (auto c = lists.begin(); c != lists.end() && !failed;) {
        const auto position = before.find(*c);
        auto next = position == before.end() ? list_all(*api, *c, s, out) : list_changes(*api, *c, position->second, s, out);
        if (next) {
            after.emplace(*c, std::move(*next));
        } else if (position != before.end() && (next.error().http_status == 410 || next.error().http_status == 400)) {
            everything();  // Google doesn't know this position any more
            c = lists.begin();
            continue;
        } else if (*c != "user" && only_this_list(next.error())) {
            s.gone.insert(*c);
        } else {
            failed = next.error();
        }
        ++c;
    }
    if (failed) {
        sdk::debug_log("the lists can't be updated: " + failed->message);
        if (failed->code == ErrorCode::Cancelled) return;
        d_.accounts.note(account, *failed);
        d_.accounts.trouble(account, failed->message);
        return describe();
    }
    for (const std::string& id : uploads) add_upload(*api, id, s, out);
    if (!out.finish(cloud::json::write(after))) return;
    bool other = false;
    {
        std::lock_guard lock(mu_);
        Space& now = space_locked(account);
        other = now.gone != s.gone;
        now.root_id = std::move(s.root_id);
        now.folders = std::move(s.folders);
        now.gone = std::move(s.gone);
        for (auto& [id, name] : s.renamed) {
            const auto it = now.known.find(id);
            if (it == now.known.end()) continue;
            it->second.name = std::move(name);
            other = true;
        }
    }
    save(account);
    if (other) describe();
}

// With the folders it is in, which may be new as well.
void Library::add_upload(cloud::DriveApi& api, const std::string& id, Space& s, Pages& out) const {
    const auto f = api.get_file(id, cloud::kCandidateFields);
    if (!f || f->trashed.value_or(false)) return;
    std::vector<std::string> parents = f->parents.value_or(std::vector<std::string>());
    for (std::size_t depth = 0; depth < kMaxDepth && !parents.empty(); ++depth) {
        const std::string parent = parents.front();
        if (parent == s.root_id || parent == f->driveId || s.folders.contains(parent)) break;
        const auto folder = api.get_file(parent, cloud::kCandidateFields);
        if (!folder) break;
        s.folders.insert(parent);
        (void)add_file(*folder, s, out);
        parents = folder->parents.value_or(std::vector<std::string>());
    }
    (void)add_file(*f, s, out);
}

// Google's list of changes can be minutes late, so a new file is looked up by its ID (§6.4).
void Library::uploaded(const std::string& account, const std::string& file) {
    const auto api = d_.accounts.api(account);
    if (!api || !cloud::is_drive_id(file)) return;
    Space s;
    {
        std::lock_guard lock(mu_);
        if (asked_.contains(account)) {  // the next sync takes it along: mpvx would take this page for its end
            uploaded_[account].insert(file);
            return;
        }
        s = space_locked(account);
    }
    Pages out(d_.mpvx, account);
    add_upload(*api, file, s, out);
    (void)out.finish(std::nullopt);
    {
        std::lock_guard lock(mu_);
        space_locked(account).folders = std::move(s.folders);
    }
    save(account);
}

} // namespace mpvx::gdrive
