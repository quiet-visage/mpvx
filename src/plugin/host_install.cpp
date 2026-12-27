// The part of Host that installs, updates and removes plugins (docs/plugin-system-spec.md §11).
#include "plugin/consent.hpp"
#include "plugin/host.hpp"

#include <algorithm>
#include <format>
#include <system_error>
#include <utility>

namespace mpvx::plugin {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

constexpr auto kAskAgain = 10min;              // the page was opened again
constexpr std::int64_t kDaily = 24 * 60 * 60;  // without being asked

[[nodiscard]] std::int64_t unix_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

[[nodiscard]] std::unexpected<Error> refuse(std::string text) {
    std::string shown = text;
    return fail(ErrorCode::NotNow, std::move(text), std::move(shown));
}

[[nodiscard]] bool newer(std::string_view a, std::string_view b) { return compare_versions(a, b).value_or(0) > 0; }

} // namespace

PluginRecord Host::record(std::string_view id) const {
    const auto it = file_.plugins.find(std::string(id));
    return it == file_.plugins.end() ? PluginRecord{} : it->second;
}

fs::path Host::bundled_folder(std::string_view id) const {
    std::error_code ec;
    fs::path folder = options_.bundled_dir / id;
    return !options_.bundled_dir.empty() && fs::is_directory(folder, ec) ? folder : fs::path();
}

// From the user's folder. If plugins.json doesn't say which version, the newest one, which then
// needs approval (E-75).
void Host::add_installed(const std::string& id) {
    const PluginRecord r = record(id);
    std::string version = r.active;
    std::error_code ec;
    if (version.empty()) {
        for (const auto& entry : fs::directory_iterator(options_.data_dir / "plugins" / id, ec)) {
            const std::string name = entry.path().filename().string();
            if (compare_versions(name, name) && (version.empty() || newer(name, version))) version = name;
        }
    }
    if (version.empty() || !fs::is_directory(store_.folder(id, version), ec)) return;
    Session* const s = add(store_.folder(id, version), r.listed ? PluginOrigin::Index : PluginOrigin::Unlisted);
    if (s) s->trial = r.trial;
}

// --- The list ---------------------------------------------------------------------------------

Catalog Host::catalog() const {
    std::lock_guard lock(views_mutex_);
    return catalog_;
}

void Host::refresh_catalog() {
    loop_.post([this] { check_index(true); });
}

// Only what is on the list: this must not become a way to make mpvx ask for any address.
void Host::repository_info(std::string_view repo, RepositoryAnswer answer) {
    loop_.post([this, repo = std::string(repo), number = ++repository_asked_, answer = std::move(answer)] {
        if (quitting_) return answer(std::unexpected(closing()));
        if (!index_) return answer(refuse("The list of plugins isn't loaded."));
        const auto entry = std::ranges::find_if(index_->plugins, [&](const IndexEntry& e) { return same_repository(e.repo, repo); });
        if (entry == index_->plugins.end()) return answer(refuse("This plugin isn't on the list any more."));
        installs_.post([this, repo = entry->repo, number, answer] {
            if (number != repository_asked_) return loop_.post([answer] { answer(fail(ErrorCode::Cancelled, "another plugin was selected")); });
            loop_.post([answer, r = packages_.client().repository(repo, options_.cache_dir / "repositories")] {
                if (!r) return answer(refuse(r.error().text));
                answer(*r);
            });
        });
    });
}

void Host::check_index(bool asked) {
    if (quitting_ || checking_index_) return;
    const auto now = Loop::Clock::now();
    if (asked && index_checked_ && now - *index_checked_ < kAskAgain) return;
    std::map<std::string, std::pair<std::string, std::int64_t>> unlisted;
    bool any = false;
    for (const auto& [id, s] : sessions_) {
        const PluginRecord r = record(id);
        any = any || !r.active.empty();
        if (s->origin == PluginOrigin::Unlisted && !r.repo.empty()) unlisted.emplace(id, std::pair(r.repo, r.repository));
    }
    if (!asked && (!options_.check_updates || !any || unix_now() - file_.update_check < kDaily)) return;
    checking_index_ = true;
    index_checked_ = now;
    save([at = unix_now()](PluginsFile& f) { f.update_check = at; });
    {
        std::lock_guard lock(views_mutex_);
        catalog_.loading = true;
    }
    changed();
    installs_.post([this, serial = file_.index_serial, unlisted = std::move(unlisted)] {
        const auto r = packages_.client().refresh(serial);
        std::map<std::string, std::string> releases;
        for (const auto& [id, from] : unlisted) {
            if (quitting_) return;
            const auto release = packages_.client().latest_release(from.first, this_platform());
            if (release && release->repository == from.second) releases.emplace(id, release->version);
        }
        loop_.post([this, r, releases = std::move(releases)] { index_checked(r, releases); });
    });
}

void Host::index_checked(const Installed<Index>& r, const std::map<std::string, std::string>& releases) {
    checking_index_ = false;
    if (!r && r.error().error == InstallError::Offline) index_checked_.reset();  // the next visit to the page tries again
    {
        std::lock_guard lock(views_mutex_);
        catalog_.loading = false;
        catalog_.problem = r ? "" : r.error().text;
    }
    if (r) {
        save([serial = r->serial](PluginsFile& f) { f.index_serial = std::max(f.index_serial, serial); });
        use_index(*r);
    }
    for (const auto& [id, version] : releases) {
        const auto it = sessions_.find(id);
        if (it == sessions_.end() || it->second->origin != PluginOrigin::Unlisted || !it->second->manifest) continue;
        if (offer_for(*it->second).empty() && newer(version, it->second->manifest->version)) it->second->offer = version;
        publish(*it->second);
    }
    changed();
}

std::string Host::offer_for(const Session& s) const {
    const IndexEntry* const e = index_ ? index_->find(s.id) : nullptr;
    if (!e || !s.manifest || s.linked || s.origin == PluginOrigin::Development) return "";
    if (s.origin == PluginOrigin::Unlisted && !same_repository(record(s.id).repo, e->repo)) return "";
    const auto offer = best_offer(*e, MPVX_VERSION, this_platform());
    return offer && newer(offer->version, s.manifest->version) ? offer->version : "";
}

void Host::update_offer(Session& s) {
    std::string offer = offer_for(s);
    // The list doesn't know the update that was found at the repository of an unlisted one.
    const bool found = s.origin == PluginOrigin::Unlisted && s.manifest && !s.offer.empty() && newer(s.offer, s.manifest->version);
    if (!offer.empty() || !found) s.offer = std::move(offer);
}

// Also what the list has withdrawn (E-70).
void Host::use_index(Index index) {
    index_ = std::move(index);
    for (const auto& [id, s] : sessions_) {
        update_offer(*s);
        if (s->supervisor.enabled() && s->reason != BlockReason::Revoked && revoked(*s)) {
            block(*s, BlockReason::Revoked, revoked_text(*s));
            loop_.post([this, notice = PluginNotice{s->id, std::format("{} was stopped, because this version has been withdrawn.", s->manifest->name), false}] {
                with_app([&] { app_.notice(notice); });
            });
        }
        publish(*s);
    }
    std::vector<CatalogEntry> available;
    std::vector<CatalogEntry> installed;
    for (const IndexEntry& e : index_->plugins) {
        if (const auto it = sessions_.find(e.id); it != sessions_.end()) {
            // Another plugin can have the same ID.
            const PluginOrigin origin = it->second->origin;
            const bool other = origin == PluginOrigin::Development || (origin == PluginOrigin::Unlisted && !same_repository(record(e.id).repo, e.repo));
            if (!other) installed.push_back({e.id, e.name, e.description, e.repo, "", e.official});
            continue;
        }
        if (const auto offer = best_offer(e, MPVX_VERSION, this_platform())) {
            available.push_back({e.id, e.name, e.description, e.repo, offer->version, e.official});
        }
    }
    std::ranges::stable_sort(available, std::greater{}, &CatalogEntry::official);
    {
        std::lock_guard lock(views_mutex_);
        catalog_.available = std::move(available);
        catalog_.installed = std::move(installed);
    }
    changed();
}

bool Host::revoked(const Session& s) const {
    if (!index_ || !s.manifest || s.origin == PluginOrigin::Development) return false;
    if (s.origin == PluginOrigin::Unlisted) {
        const IndexEntry* const e = index_->find(s.id);
        if (!e || !same_repository(e->repo, record(s.id).repo)) return false;  // another plugin with the same ID
    }
    return index_->revoked(s.id, s.manifest->version);
}

std::string Host::revoked_text(const Session& s) {
    return std::format("Version {} of {} has been withdrawn, for example because it isn't safe. {}", s.manifest->version, s.manifest->name,
                       s.offer.empty() ? "There is no newer one yet." : std::format("Update it to {}.", s.offer));
}

// --- Installing -------------------------------------------------------------------------------

void Host::install(std::string_view id, ConsentAnswer answer) {
    loop_.post([this, id = std::string(id), answer = std::move(answer)] {
        if (quitting_) return answer(std::unexpected(closing()));
        const auto session = sessions_.find(id);
        const PluginRecord r = record(id);
        const IndexEntry* const entry = index_ ? index_->find(id) : nullptr;
        // An update of an unlisted plugin comes from its repository, unless the list has it now.
        if (session != sessions_.end() && session->second->origin == PluginOrigin::Unlisted && (!entry || !same_repository(entry->repo, r.repo))) {
            if (r.repo.empty()) return answer(refuse("mpvx doesn't know where this plugin came from. Remove it, then install it again."));
            installs_.post([this, r, answer] {
                loop_.post([this, answer, c = packages_.unlisted(r.repo, r.repository)] { ask_consent(c, answer); });
            });
            return;
        }
        if (!entry) return answer(refuse("This plugin isn't on the list any more."));
        installs_.post([this, e = *entry, answer] {
            loop_.post([this, answer, c = packages_.listed(e, MPVX_VERSION)] { ask_consent(c, answer); });
        });
    });
}

void Host::install_unlisted(std::string_view repo, ConsentAnswer answer) {
    loop_.post([this, repo = std::string(repo), answer = std::move(answer)] {
        if (quitting_) return answer(std::unexpected(closing()));
        if (!is_repository(repo)) return answer(refuse("Enter the owner and the name of the repository, such as owner/plugin."));
        // Reviewed and pinned if the list has it.
        if (index_) {
            const auto listed = std::ranges::find_if(index_->plugins, [&](const IndexEntry& e) { return same_repository(e.repo, repo); });
            if (listed != index_->plugins.end()) return install(listed->id, answer);
        }
        installs_.post([this, repo, answer] {
            loop_.post([this, answer, c = packages_.unlisted(repo, 0)] { ask_consent(c, answer); });
        });
    });
}

// Whether what is left of a plugin with this ID, if anything, belongs to `c`. The repository's name isn't enough:
// somebody else can get it after the account was deleted, but not its number, which the list doesn't have.
bool Host::same_owner(const Candidate& c) const {
    const PluginRecord r = record(c.manifest.id);
    return same_repository(r.repo, c.repo) && (r.repository == 0 || c.repository == 0 || r.repository == c.repository);
}

// Why a plugin can't take this ID; "" = it can.
std::string Host::conflict(const Candidate& c) const {
    const auto it = sessions_.find(c.manifest.id);
    const PluginRecord r = record(c.manifest.id);
    if (it != sessions_.end() && it->second->origin == PluginOrigin::Development) {
        return std::format("\"{}\" is loaded with --plugin-dev. Start mpvx without it first.", c.manifest.id);
    }
    if (c.origin == PluginOrigin::Unlisted && !bundled_folder(c.manifest.id).empty()) return std::format("The ID \"{}\" belongs to a plugin that comes with mpvx.", c.manifest.id);
    // Its data and approvals belong to the plugin that has the ID now.
    if (!r.repo.empty() && !same_owner(c)) {
        const bool new_owner = same_repository(r.repo, c.repo);
        if (it != sessions_.end() && new_owner) return std::string(install_error_text(InstallError::RepositoryChanged));
        if (it != sessions_.end()) return std::format("Another plugin with the ID \"{}\" is installed, from {}. Remove it first.", c.manifest.id, r.repo);
        std::error_code ec;
        const fs::path data = options_.state_dir / "plugins" / c.manifest.id;
        if (fs::exists(data, ec)) {
            return std::format("Another plugin with the ID \"{}\", from {}{}, left its data in {}. Delete that folder first.", c.manifest.id, new_owner ? "an earlier " : "",
                               r.repo, data.string());
        }
    }
    return "";
}

Consent Host::consent_for(std::uint64_t ticket, const Candidate& c, const std::vector<std::string>& approved) const {
    Consent out;
    out.ticket = ticket;
    out.id = c.manifest.id;
    out.name = c.manifest.name;
    out.author = c.manifest.author;
    out.version = c.manifest.version;
    out.source = c.repo;
    out.origin = c.origin;
    out.old_list = c.origin == PluginOrigin::Index && index_ && index_->outdated(std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
    out.permissions = permission_lines(c.manifest, approved);
    const auto it = sessions_.find(c.manifest.id);
    if (it != sessions_.end() && it->second->manifest && it->second->folder != c.folder) out.replaces = it->second->manifest->version;
    out.other_owner = !record(c.manifest.id).repo.empty() && !same_owner(c);
    return out;
}

void Host::ask_consent(Installed<Candidate> c, const ConsentAnswer& answer) {
    if (quitting_) return answer(std::unexpected(closing()));  // .staging is emptied after a day
    if (!c) return answer(refuse(c.error().text));
    const auto discard_it = [&] { installs_.post([this, gone = *c] { packages_.discard(gone); }); };
    if (std::string why = conflict(*c); !why.empty()) {
        discard_it();
        return answer(refuse(std::move(why)));
    }
    if (c->manifest.protocol != kProtocol) {
        discard_it();
        return answer(refuse(std::format("{} needs a different version of mpvx.", c->manifest.name)));
    }
    const auto it = sessions_.find(c->manifest.id);
    const Session* const now = it == sessions_.end() || !it->second->manifest ? nullptr : it->second.get();
    const PluginRecord r = record(c->manifest.id);
    // Ones that come with mpvx have what they ask for.
    const std::vector<std::string> approved = now && now->origin == PluginOrigin::Bundled ? approval_of(*now->manifest) : r.approved;
    const bool installed = now && covers(approved, approval_of(*now->manifest));
    if (installed && !newer(c->manifest.version, now->manifest->version)) {
        discard_it();
        return answer(std::optional<Consent>{});
    }
    // Somebody has reviewed what comes from the list, which can be missing at the moment.
    const bool unreviewed = c->origin == PluginOrigin::Unlisted && r.listed;
    const auto chosen = values_.find(c->manifest.id);
    const bool other = !r.repo.empty() && !same_owner(*c);  // then the window forgets what was chosen
    std::vector<PermissionLine> grants = grant_lines(c->manifest, now ? &*now->manifest : nullptr, chosen == values_.end() || other ? PluginSettings{} : chosen->second);
    if (installed && !unreviewed && grants.empty() && covers(approved, approval_of(c->manifest))) {
        return commit(std::move(*c), [answer](Result<void> done) {
            if (!done) return answer(std::unexpected(done.error()));
            answer(std::optional<Consent>{});
        });
    }
    const std::uint64_t ticket = ++last_ticket_;
    Consent consent = consent_for(ticket, *c, installed ? approved : std::vector<std::string>{});
    for (PermissionLine& line : grants) line.added = installed;
    consent.permissions.append_range(std::move(grants));
    tickets_.emplace(ticket, Ticket{std::move(*c), false});
    answer(std::optional(std::move(consent)));
}

void Host::review(std::string_view id, ConsentAnswer answer) {
    loop_.post([this, id = std::string(id), answer = std::move(answer)] {
        const auto it = sessions_.find(id);
        if (quitting_ || it == sessions_.end() || !it->second->manifest) return answer(refuse("This plugin isn't installed."));
        const Session& s = *it->second;
        const PluginRecord r = record(id);
        const std::uint64_t ticket = ++last_ticket_;
        const Candidate c{*s.manifest, s.origin, r.repo, r.repository, s.folder};
        tickets_.emplace(ticket, Ticket{c, true});
        answer(std::optional(consent_for(ticket, c, r.approved)));
    });
}

void Host::approve(std::uint64_t ticket, Answer answer) {
    loop_.post([this, ticket, answer = std::move(answer)] {
        auto node = tickets_.extract(ticket);
        if (quitting_ || node.empty()) return answer(refuse("This request isn't open any more."));
        Candidate& c = node.mapped().candidate;
        if (!node.mapped().installed) return commit(std::move(c), answer);
        const auto it = sessions_.find(c.manifest.id);
        if (it == sessions_.end() || it->second->folder != c.folder) return answer(refuse("This plugin was changed in the meantime."));
        save([c](PluginsFile& f) {
            PluginRecord& r = f.plugins[c.manifest.id];
            r.active = c.manifest.version;
            r.approved = approval_of(c.manifest);
        });
        answer({});
        check(*it->second, Event::Activate);
    });
}

void Host::discard(std::uint64_t ticket) {
    loop_.post([this, ticket] {
        const auto node = tickets_.extract(ticket);
        if (node.empty() || node.mapped().installed) return;
        installs_.post([this, c = node.mapped().candidate] { packages_.discard(c); });
    });
}

// The user has agreed to everything `c` asks for.
void Host::commit(Candidate c, Answer answer) {
    // The passwords are saved by ID only. Those of another plugin that had it must not be for this one, or for a later
    // version of it.
    if (!sessions_.contains(c.manifest.id) && !record(c.manifest.id).repo.empty() && !same_owner(c)) {
        const std::string id = c.manifest.id;
        return secrets_->forget(id, [this, c = std::move(c), answer = std::move(answer)](const Result<void>& r) mutable {
            if (r) return put(std::move(c), std::move(answer));
            installs_.post([this, c] { packages_.discard(c); });
            answer(refuse(std::format("The passwords of an earlier plugin with the ID \"{}\" can't be deleted. {}", c.manifest.id, r.error().user_message)));
        });
    }
    put(std::move(c), std::move(answer));
}

void Host::put(Candidate c, Answer answer) {
    installs_.post([this, c = std::move(c), answer = std::move(answer)] {
        // A version that didn't start was left there. The one that was just checked takes its place.
        const PluginsFile file = registry_.load();  // another window may use it
        const auto r = file.plugins.find(c.manifest.id);
        const bool used = r != file.plugins.end() && (r->second.active == c.manifest.version || r->second.previous == c.manifest.version);
        if (!used) store_.remove_version(c.manifest.id, c.manifest.version);
        auto folder = store_.put(c.folder, c.manifest);
        loop_.post([this, c, answer, folder = std::move(folder)] {
            if (!folder) return answer(refuse(std::string(install_error_text(folder.error()))));
            if (quitting_) return answer(std::unexpected(closing()));
            committed(c, *folder);
            answer({});
        });
    });
}

void Host::committed(const Candidate& c, const fs::path& folder) {
    const std::string& id = c.manifest.id;
    const auto it = sessions_.find(id);
    const bool updates = it != sessions_.end() && it->second->manifest;
    save([c, updates, inherits = it != sessions_.end() || same_owner(c)](PluginsFile& f) {
        PluginRecord& r = f.plugins[c.manifest.id];
        if (!inherits) r = {};
        // Until the new version has started, the old one may have to run again.
        std::vector<std::string> approved = approval_of(c.manifest);
        if (updates) approved.append_range(r.approved);
        if (r.active != c.manifest.version) r.previous = std::exchange(r.active, c.manifest.version);
        if (c.origin == PluginOrigin::Unlisted || !r.listed) r.no_isolation = false;  // that was for the old code
        r.approved = std::move(approved);
        r.trial = updates;
        r.listed = c.origin == PluginOrigin::Index;
        r.repo = c.repo;
        r.repository = c.repository;
        r.failed_version.clear();
    });
    if (it != sessions_.end()) {
        Session& s = *it->second;
        const PluginState state = s.supervisor.state();
        change(s, {.folder = folder, .origin = c.origin, .start = state == PluginState::Ready || state == PluginState::Starting || state == PluginState::Backoff});
        return;
    }
    add_installed(id);
    activate_wanted();
    if (index_) use_index(*index_);  // it isn't available any more
    changed();
}

void Host::remove(std::string_view id, bool with_data) {
    post_to(id, [this, with_data](Session& s) {
        if (s.origin == PluginOrigin::Index || s.origin == PluginOrigin::Unlisted) change(s, {.remove = true, .with_data = with_data, .folder = {}});
    });
}

// --- Changing versions ------------------------------------------------------------------------

// Once its process has ended.
void Host::change(Session& s, Change c) {
    s.change = std::move(c);
    if (s.run) apply(s, Event::Block);
    loop_.post([this] { continue_changes(); });
}

void Host::continue_changes() {
    if (quitting_) return;
    std::vector<std::string> ready;
    for (const auto& [id, s] : sessions_) {
        const bool ends = std::ranges::any_of(ending_, [&](const auto& run) { return run->session == s.get(); });
        const PluginState state = s->supervisor.state();
        // Its start was on the way when the change came.
        if (s->change && (state == PluginState::Starting || state == PluginState::Ready)) apply(*s, Event::Block);
        if (s->change && !s->run && !ends) ready.push_back(id);
    }
    for (const std::string& id : ready) {
        Session& s = *sessions_.find(id)->second;
        const Change c = *std::exchange(s.change, std::nullopt);
        if (c.remove) {
            erase(id, c.with_data);
        } else {
            replace_version(s, c);
        }
    }
}

void Host::replace_version(Session& s, const Change& c) {
    loop_.cancel(std::exchange(s.backoff, 0));
    ++s.generation;
    s.checking = false;
    const bool other = s.folder != c.folder;
    s.folder = c.folder;
    s.origin = c.origin;
    const PluginRecord r = record(s.id);
    s.trial = r.trial;
    s.allowed_without = r.no_isolation;
    s.supervisor = Supervisor(s.supervisor.enabled(), false);
    s.reason = BlockReason::None;
    s.message.clear();
    s.commands.clear();
    use_manifest(s, load_package(s.folder));
    update_offer(s);
    if (other) say(s, std::format("version {} is installed", s.manifest ? s.manifest->version : "?"));
    publish(s);
    if (c.start || !s.waiting.empty() || wanted(s)) check(s, Event::Activate);
}

void Host::erase(const std::string& id, bool with_data) {
    const auto it = sessions_.find(id);
    loop_.cancel(std::exchange(it->second->backoff, 0));
    drop_waiting(*it->second, "It was removed.");
    const bool has_secrets = !it->second->manifest || it->second->manifest->has(Permission::Secrets);
    sessions_.erase(it);
    {
        std::lock_guard lock(views_mutex_);
        published_.erase(id);
    }
    // Its library folders stay in the user's list (§12.3), but not what was in them.
    if (std::ranges::contains(scheme_table().rules(), id, &SchemeRule::owner)) {
        const auto provider = hub_->provider(id);
        (void)provider->set_presence(RemotePresence::NotInstalled);
        for (const std::string& space : provider->index().spaces()) provider->index().forget(space);
        with_app([this] { app_.sources_changed(); });
    }
    save([id, with_data, has_secrets](PluginsFile& f) {
        const PluginRecord old = std::exchange(f.plugins[id], {});
        if (with_data && !has_secrets) return (void)f.plugins.erase(id);
        // What stays says whose data it is, and lets it go on when the plugin is back.
        PluginRecord& kept = f.plugins[id];
        kept.repo = old.repo;
        kept.repository = old.repository;
        if (with_data) return;
        kept.autostart = old.autostart;
        kept.suggested = old.suggested;
    });
    std::vector<fs::path> folders{options_.cache_dir / "plugins" / id};
    if (with_data) {
        folders.push_back(options_.state_dir / "plugins" / id);
    }
    if (with_data && has_secrets) {
        secrets_->forget(id, [this, id](const Result<void>& r) {
            // Now nothing is left of it. Until then, commit() has to know whose passwords they are.
            if (r && !sessions_.contains(id)) return save([id](PluginsFile& f) { f.plugins.erase(id); });
            if (r) return;
            with_app([&] { app_.notice({"", std::format("The passwords of \"{}\" are still in your keyring: they couldn't be deleted.", id), false}); });
        });
    }
    installs_.post([this, id, folders = std::move(folders)] {
        store_.remove(id);
        std::ranges::for_each(folders, remove_tree);
        loop_.post([this, id] { restore_bundled(id); });
    });
    if (index_ && bundled_folder(id).empty()) use_index(*index_);  // it is available again
    changed();
}

// The version that comes with mpvx is back. Not before the folders are gone: it would use them.
void Host::restore_bundled(const std::string& id) {
    const fs::path folder = bundled_folder(id);
    if (quitting_ || folder.empty() || !add(folder, PluginOrigin::Bundled)) return;
    if (index_) use_index(*index_);
    activate_wanted();
    changed();
}

void Host::proved(Session& s) {
    if (!std::exchange(s.trial, false)) return;
    save([id = s.id, approved = approval_of(*s.manifest)](PluginsFile& f) {
        PluginRecord& r = f.plugins[id];
        r.trial = false;
        r.approved = approved;
    });
    const PluginRecord r = record(s.id);
    installs_.post([this, id = s.id, r] { store_.prune(id, r.active, r.previous); });
}

// §11.4, step 6.
void Host::roll_back(Session& s) {
    s.trial = false;
    const PluginRecord r = record(s.id);
    std::error_code ec;
    fs::path folder = r.previous.empty() ? fs::path() : store_.folder(s.id, r.previous);
    const fs::path bundled = bundled_folder(s.id);
    const auto shipped = bundled.empty() ? std::unexpected(ManifestError{}) : load_package(bundled);
    const bool own = !folder.empty() && fs::is_directory(folder, ec) && !(shipped && newer(shipped->version, r.previous));  // E-74
    if (!own) folder = bundled;
    const auto old = folder.empty() ? std::unexpected(ManifestError{}) : load_package(folder);
    save([id = s.id, found = old.has_value(), active = own ? r.previous : "", approved = own && old ? approval_of(*old) : std::vector<std::string>{}](PluginsFile& f) {
        PluginRecord& changed = f.plugins[id];
        changed.trial = false;
        if (!found) return;
        changed.active = active;
        changed.previous.clear();
        changed.approved = approved;
        changed.failed_version.clear();
    });
    if (!old) return;
    const std::string failed = s.manifest ? s.manifest->version : r.active;
    problem(s, std::format("version {} didn't start, so {} is used again", failed, old->version));
    loop_.post([this, notice = PluginNotice{s.id, std::format("{} went back to version {}, because {} didn't start.", old->name, old->version, failed), false}] {
        with_app([&] { app_.notice(notice); });
    });
    // Its origin is that of the record: an update can come from the list for one that didn't.
    change(s, {.folder = folder, .origin = !own ? PluginOrigin::Bundled : r.listed ? PluginOrigin::Index : PluginOrigin::Unlisted, .start = true});
}

} // namespace mpvx::plugin
