#include "plugin/remote_sync.hpp"

#include "mpvx/config.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/source.hpp"
#include "sdk/channel.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <memory>

namespace mpvx::plugin {

namespace {

constexpr std::size_t kMaxText = 300;  // characters

[[nodiscard]] std::optional<RemoteRoot::State> state_from(std::string_view s) {
    using enum RemoteRoot::State;
    constexpr std::array<std::pair<std::string_view, RemoteRoot::State>, 5> names{
        {{"ready", Ready}, {"connecting", Connecting}, {"offline", Offline}, {"needs_sign_in", NeedsSignIn}, {"missing", Missing}}};
    const auto it = std::ranges::find(names, s, &std::pair<std::string_view, RemoteRoot::State>::first);
    return it == names.end() ? std::nullopt : std::optional(it->second);
}

[[nodiscard]] std::optional<NodeKind> kind_from(std::string_view s) {
    constexpr std::array<std::pair<std::string_view, NodeKind>, 4> names{
        {{"folder", NodeKind::Folder}, {"video", NodeKind::Video}, {"subtitle", NodeKind::Subtitle}, {"image", NodeKind::Image}}};
    const auto it = std::ranges::find(names, s, &std::pair<std::string_view, NodeKind>::first);
    return it == names.end() ? std::nullopt : std::optional(it->second);
}

[[nodiscard]] Result<Node> node_from(wire::NodeWire n) {
    Result<Node> out(std::in_place);
    const auto kind = kind_from(n.kind);
    if (!kind) {
        out = fail(ErrorCode::InvalidParams, std::format("the entry \"{}\" has the unknown kind \"{}\"", truncate_chars(n.id, 100), truncate_chars(n.kind, 20)));
        return out;
    }
    out->id = std::move(n.id);
    out->name = std::move(n.name);
    out->kind = *kind;
    if (n.parents) out->parents = std::move(*n.parents);
    out->target = std::move(n.target).value_or("");
    out->tag = std::move(n.tag).value_or("");
    out->size = n.size;
    out->mtime_ms = n.mtime_ms;
    out->duration = n.duration;
    out->width = n.width;
    out->height = n.height;
    out->thumb = n.thumb.value_or(false);
    return out;
}

[[nodiscard]] Result<Page> page_from(wire::PageParams p) {
    Result<Page> out(std::in_place);
    out->space = std::move(p.space);
    out->reset = p.reset.value_or(false);
    if (p.remove) out->remove = std::move(*p.remove);
    out->cursor = std::move(p.cursor);
    out->done = p.done;
    for (wire::NodeWire& w : p.upsert ? *p.upsert : std::vector<wire::NodeWire>{}) {
        auto n = node_from(std::move(w));
        if (!n) {
            out = std::unexpected(std::move(n).error());
            return out;
        }
        out->upsert.push_back(std::move(*n));
    }
    return out;
}

// What is wrong with it, for `refused`; "" = nothing.
[[nodiscard]] std::string_view problem_with(const std::string& plugin, const wire::Root& r) {
    const SchemeTable& table = scheme_table();
    if (table.owner(r.uri) != plugin) return "foreign_scheme";
    const auto uri = table.parse(r.uri);
    const bool ok = uri && uri->kind != RemoteUriKind::File && uri->space == r.space && is_remote_id(r.folder) && !r.name.empty() && state_from(r.state);
    return ok ? "" : "invalid";
}

} // namespace

void RemoteSync::roots(const std::string& plugin, bool commanding, const Json& params, const Reply& reply) {
    auto p = wire::decode<wire::RootsParams>(params);
    if (!p) return reply(std::unexpected(p.error()));
    if (p->roots.size() > kMaxDescribedRoots) return reply(fail(ErrorCode::InvalidParams, std::format("At most {} folders.", kMaxDescribedRoots)));
    const std::vector<std::string> forget = p->forget.value_or(std::vector<std::string>{});
    if (!forget.empty() && !commanding) return reply(fail(ErrorCode::NotNow, "\"forget\" works only while a command is running."));

    std::vector<std::string> user = d_.app.library_roots();
    const std::vector<std::string> before = user;
    const std::vector<std::string> suggested = d_.suggested(plugin);
    std::erase_if(user, [&](const std::string& uri) { return std::ranges::contains(forget, uri) && scheme_table().owner(uri) == plugin; });
    std::vector<std::string> removed;
    std::ranges::copy_if(before, std::back_inserter(removed), [&](const std::string& uri) { return !std::ranges::contains(user, uri); });

    wire::RootsResult result;
    std::vector<RemoteRoot> described;
    for (wire::Root& r : p->roots) {
        if (const std::string_view why = problem_with(plugin, r); !why.empty()) {
            result.refused.push_back({truncate_chars(r.uri, kMaxText), std::string(why)});
            continue;
        }
        if (r.add.value_or(false)) {
            // One that the user removed doesn't come back by itself.
            if (std::ranges::contains(user, r.uri) || (!commanding && std::ranges::contains(suggested, r.uri))) {
                result.refused.push_back({r.uri, "already_added"});
            } else if (user.size() >= kMaxLibraryRoots) {
                result.refused.push_back({r.uri, "limit"});
            } else {
                user.push_back(r.uri);
                result.added.push_back(r.uri);
            }
        }
        RemoteRoot d;
        d.uri = std::move(r.uri);
        d.space = std::move(r.space);
        d.folder = std::move(r.folder);
        d.name = truncate_chars(r.name, kMaxText);
        d.detail = truncate_chars(r.detail.value_or(""), kMaxText);
        d.state = *state_from(r.state);
        d.message = truncate_chars(r.message.value_or(""), kMaxText);
        if (r.action) d.action = ErrorAction{truncate_chars(r.action->label, 40), r.action->command, r.action->args ? r.action->args->str : ""};
        described.push_back(std::move(d));
    }
    const auto provider = d_.hub.provider(plugin);
    provider->set_roots(std::move(described));
    if (!result.added.empty()) d_.remember(plugin, result.added);
    if (!result.added.empty() || !removed.empty()) d_.app.change_library_roots(result.added, removed);

    const std::set<std::string> used = spaces_in_use(plugin, user);
    for (const std::string& space : provider->index().spaces()) {
        if (used.contains(space)) continue;
        if (const auto it = spaces_.find({plugin, space}); it != spaces_.end()) {
            d_.cancel(it->second.silence);
            spaces_.erase(it);
        }
        provider->index().abandon_sync(space);
        d_.read([provider, space] { provider->index().forget(space); });
    }
    drop_unready(plugin);
    d_.app.sources_changed();
    reply(wire::encode(result));
    sync_new(plugin);
}

// Nobody can list a space that can't be reached. Once it can, it is listed again.
void RemoteSync::drop_unready(const std::string& plugin) {
    const auto provider = d_.hub.provider(plugin);
    const std::vector<RemoteRoot> all = provider->roots();
    for (auto& [key, s] : spaces_) {
        const auto usable = [&](const RemoteRoot& r) { return r.space == key.second && (r.state == RemoteRoot::State::Ready || r.state == RemoteRoot::State::Connecting); };
        if (key.first != plugin || !s.started || std::ranges::any_of(all, usable)) continue;
        d_.cancel(s.silence);
        s = {};
        provider->index().abandon_sync(key.second);
    }
}

// Of folders that the user has, or that the plugin offers.
std::set<std::string> RemoteSync::spaces_in_use(const std::string& plugin, const std::vector<std::string>& user_roots) const {
    std::set<std::string> out;
    const SchemeTable& table = scheme_table();
    for (const std::string& uri : user_roots) {
        const auto u = table.owner(uri) == plugin ? table.parse(uri) : std::nullopt;
        if (u) out.insert(u->space);
    }
    for (const RemoteRoot& r : d_.hub.provider(plugin)->roots()) out.insert(r.space);
    return out;
}

void RemoteSync::load(const std::string& plugin) {
    if (!loaded_.try_emplace(plugin, false).second) return;
    d_.read([this, plugin, provider = d_.hub.provider(plugin), post = d_.post] {
        provider->load();
        post([this, plugin] {
            loaded_[plugin] = true;
            d_.app.sources_changed();
            sync_new(plugin);
        });
    });
}

void RemoteSync::sync_new(const std::string& plugin) {
    const auto provider = d_.hub.provider(plugin);
    for (const std::string& uri : d_.app.library_roots()) {
        if (scheme_table().owner(uri) != plugin) continue;
        const RemoteRoot r = provider->root(uri);
        if (r.state != RemoteRoot::State::Ready) continue;
        const auto it = spaces_.find({plugin, r.space});
        if (it == spaces_.end() || !it->second.started || !it->second.folders.contains(uri)) sync(plugin, r.space);
    }
}

void RemoteSync::sync_all(const std::string& plugin, bool asked) {
    const auto provider = d_.hub.provider(plugin);
    std::set<std::string> spaces;
    for (const std::string& uri : d_.app.library_roots()) {
        if (scheme_table().owner(uri) != plugin) continue;
        const RemoteRoot r = provider->root(uri);
        // One that is offline may be back. Only the plugin can tell, so it is asked too.
        if (r.state == RemoteRoot::State::Ready || (r.state == RemoteRoot::State::Offline && !r.space.empty())) spaces.insert(r.space);
    }
    for (const std::string& space : spaces) {
        const auto it = spaces_.find({plugin, space});
        const bool recent = it != spaces_.end() && it->second.started && d_.now() < *it->second.started + kSyncInterval;
        if (asked || !recent) sync(plugin, space);
    }
}

void RemoteSync::sync(const std::string& plugin, const std::string& space) {
    if (const auto it = loaded_.find(plugin); it == loaded_.end() || !it->second) return load(plugin);
    const auto provider = d_.hub.provider(plugin);
    const Key key(plugin, space);
    std::set<std::string> folders;
    for (const std::string& uri : d_.app.library_roots()) {
        if (scheme_table().owner(uri) != plugin) continue;
        const RemoteRoot r = provider->root(uri);
        if (r.space == space && (r.state == RemoteRoot::State::Ready || r.state == RemoteRoot::State::Offline)) folders.insert(uri);
    }
    if (!provider->index().begin_sync(space)) {  // running already
        Space& s = spaces_[key];
        if (!std::ranges::includes(s.folders, folders)) s.again = true;
        return;
    }
    spaces_[key].started = d_.now();
    spaces_[key].folders = std::move(folders);
    wait_for_page(key);
    d_.ask(plugin, "library.sync", wire::encode_with_nulls(wire::SyncParams{space, provider->index().cursor(space)}), kSyncDeadline, [this, key](const Result<Json>& r) {
        // A plugin that has stopped is asked again when it is back.
        if (!r && spaces_.contains(key)) give_up(key, r.error().user_message.empty() ? "The list of videos can't be updated." : r.error().user_message);
    });
}

void RemoteSync::wait_for_page(const Key& key) {
    Space& s = spaces_[key];
    d_.cancel(s.silence);
    s.silence = d_.after(kSyncSilence, [this, key] {
        spaces_[key].silence = 0;
        give_up(key, std::format("{} stopped answering.", d_.hub.provider(key.first)->name()));
    });
}

void RemoteSync::give_up(const Key& key, std::string message) {
    d_.cancel(std::exchange(spaces_[key].silence, 0));
    spaces_[key].again = false;
    const auto provider = d_.hub.provider(key.first);
    provider->index().abandon_sync(key.second);
    (void)provider->set_problem(key.second, std::move(message));
    d_.app.sources_changed();
}

void RemoteSync::page(const std::string& plugin, const Json& params, Reply reply) {
    auto wire_page = wire::decode<wire::PageParams>(params);
    if (!wire_page) {
        // It can't be told which list this was for. T11 keeps it in the order of the pages.
        d_.read([provider = d_.hub.provider(plugin)] {
            for (const std::string& space : provider->index().spaces()) provider->index().refuse(space);
        });
        return reply(std::unexpected(wire_page.error()));
    }
    const std::string space = wire_page->space;
    const bool alone = wire_page->done && !wire_page->reset.value_or(false) && !wire_page->cursor;
    auto page = page_from(std::move(*wire_page));
    if (!page) {
        if (!alone) d_.read([provider = d_.hub.provider(plugin), space] { provider->index().refuse(space); });
        return reply(std::unexpected(page.error()));
    }
    if (!spaces_in_use(plugin, d_.app.library_roots()).contains(page->space)) {
        return reply(fail(ErrorCode::InvalidParams, std::format("No library folder uses the space \"{}\".", truncate_chars(page->space, 100))));
    }
    const Key key(plugin, page->space);
    if (const auto it = spaces_.find(key); it != spaces_.end() && it->second.silence != 0) wait_for_page(key);
    // Saving a large library takes a while. T11 keeps the pages in order.
    d_.read([this, key, provider = d_.hub.provider(plugin), page = std::move(*page), post = d_.post, reply = std::move(reply)]() mutable {
        auto r = provider->index().apply(std::move(page));
        post([this, key, r = std::move(r), reply = std::move(reply)] { applied(key, r, reply); });
    });
}

void RemoteSync::applied(const Key& key, const Result<RemoteIndex::Applied>& r, const Reply& reply) {
    if (!r) {
        if (r.error().message == kLibraryTooLarge) give_up(key, std::string(kLibraryTooLarge) + ".");
        if (r.error().message == kPageMissing) give_up(key, "The list of videos can't be updated.");
        return reply(std::unexpected(r.error()));
    }
    bool news = r->changed;
    if (r->ended) {
        if (const auto it = spaces_.find(key); it != spaces_.end()) d_.cancel(std::exchange(it->second.silence, 0));
        news = d_.hub.provider(key.first)->set_problem(key.second, "") || news;
    }
    if (news) d_.app.sources_changed();  // the library is scanned again
    reply(Json("null"));
    if (const auto it = spaces_.find(key); r->ended && it != spaces_.end() && std::exchange(it->second.again, false)) sync(key.first, key.second);
}

void RemoteSync::stopped(const std::string& plugin) {
    const auto provider = d_.hub.provider(plugin);
    for (auto it = spaces_.begin(); it != spaces_.end();) {
        if (it->first.first != plugin) {
            ++it;
            continue;
        }
        d_.cancel(it->second.silence);
        provider->index().abandon_sync(it->first.second);
        it = spaces_.erase(it);
    }
    provider->stopped();
    d_.app.sources_changed();
}

} // namespace mpvx::plugin
