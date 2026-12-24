#include "plugin/remote_provider.hpp"

#include "fs_util.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/source.hpp"
#include "sdk/channel.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <set>
#include <utility>

namespace mpvx::plugin {

namespace saved {  // the file with the descriptions

struct Root {
    std::string uri, space, folder, name;
    std::optional<std::string> detail;
};
struct Roots {
    std::vector<Root> roots;
};

} // namespace saved

namespace {

[[nodiscard]] HttpSource http_source(wire::HttpSource h) {
    HttpSource out{std::move(h.url), {}, h.expires_in_s};
    if (h.headers) out.headers.assign(h.headers->begin(), h.headers->end());
    return out;
}

using State = RemoteRoot::State;

[[nodiscard]] std::string stem_of(const std::string& name) { return name.substr(0, name.rfind('.')); }

[[nodiscard]] std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return s;
}

[[nodiscard]] SourceEntry entry_for(const Node& n) {
    SourceEntry e;
    e.id = n.id;
    e.name = n.name;
    e.is_dir = n.kind == NodeKind::Folder;
    e.is_file = !e.is_dir;
    e.video = n.kind == NodeKind::Video;
    e.native = &n;
    return e;
}

void fill(SourceEntry& e, const Node& n) {
    e.size = n.size.value_or(0);
    constexpr std::int64_t kMost = std::numeric_limits<std::int64_t>::max() / 1'000'000;
    e.mtime_ns = std::clamp(n.mtime_ms.value_or(0), -kMost, kMost) * 1'000'000;
    e.content_tag = n.tag;
    if (n.duration || n.width) e.hint = MediaHint{n.duration.value_or(0), n.width.value_or(0), n.height.value_or(0)};
}

} // namespace

// --- RemoteProvider -----------------------------------------------------------------------------

RemoteProvider::RemoteProvider(Setup setup, Ask ask) : setup_(std::move(setup)), ask_(std::move(ask)), index_(setup_.cache_dir / "mirror") {}

std::string RemoteProvider::name() const {
    std::lock_guard lock(mu_);
    return name_.empty() ? setup_.id : name_;
}

void RemoteProvider::use_manifest(std::string name, std::vector<std::string> stream_hosts) {
    std::lock_guard lock(mu_);
    name_ = std::move(name);
    stream_hosts_ = std::move(stream_hosts);
}

std::vector<std::string> RemoteProvider::stream_hosts() const {
    std::lock_guard lock(mu_);
    return stream_hosts_;
}

bool RemoteProvider::set_presence(RemotePresence p) {
    std::lock_guard lock(mu_);
    return std::exchange(presence_, p) != p;
}

RemotePresence RemoteProvider::presence() const {
    std::lock_guard lock(mu_);
    return presence_;
}

void RemoteProvider::load() {
    (void)index_.load();  // a damaged space is listed again
    std::ifstream in(roots_file(), std::ios::binary);
    const auto file = sdk::json::read<saved::Roots>(std::string(std::istreambuf_iterator<char>(in), {}));
    std::lock_guard lock(mu_);
    if (!file || described_) return;
    for (const saved::Root& r : file->roots) roots_[r.uri] = {State::Connecting, r.uri, r.space, r.folder, r.name, r.detail.value_or(""), {}, {}};
}

void RemoteProvider::set_roots(std::vector<RemoteRoot> roots) {
    saved::Roots file;
    for (const RemoteRoot& r : roots) file.roots.push_back({r.uri, r.space, r.folder, r.name, r.detail.empty() ? std::nullopt : std::optional(r.detail)});
    {
        std::lock_guard lock(mu_);
        described_ = true;
        roots_.clear();
        for (RemoteRoot& r : roots) {
            std::string uri = r.uri;
            roots_.insert_or_assign(std::move(uri), std::move(r));
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(setup_.cache_dir, ec);
    (void)write_file_atomic(roots_file(), sdk::json::write(file), /*durable=*/false);
}

RemoteRoot RemoteProvider::root(std::string_view uri) const {
    std::lock_guard lock(mu_);
    const auto it = roots_.find(uri);
    RemoteRoot r;
    if (it != roots_.end()) {
        r = it->second;
    } else {
        r.uri = uri;
        r.state = described_ ? State::Missing : State::Connecting;
    }
    const auto problem = problems_.find(r.space);
    if (r.state == State::Ready && problem != problems_.end()) {
        r.state = State::Offline;
        r.message = problem->second;
    }
    if (presence_ != RemotePresence::Usable) r.state = State::Missing;
    return r;
}

std::vector<RemoteRoot> RemoteProvider::roots() const {
    std::lock_guard lock(mu_);
    std::vector<RemoteRoot> out;
    for (const auto& [uri, r] : roots_) out.push_back(r);
    return out;
}

void RemoteProvider::stopped() {
    std::lock_guard lock(mu_);
    described_ = false;
    problems_.clear();
    for (auto& [uri, r] : roots_) {
        r.state = State::Connecting;
        r.message.clear();
        r.action.reset();
    }
}

bool RemoteProvider::set_problem(std::string_view space, std::string message) {
    std::lock_guard lock(mu_);
    const auto it = problems_.find(space);
    if (message == (it == problems_.end() ? std::string() : it->second)) return false;
    if (message.empty()) problems_.erase(it);
    else problems_.insert_or_assign(std::string(space), std::move(message));
    return true;
}

Result<RemoteFileInfo> RemoteProvider::open(std::string_view uri, const std::atomic<bool>* cancel) {
    Result<RemoteFileInfo> out(std::in_place);
    const SchemeTable& table = scheme_table();
    const auto address = table.parse(uri);
    if (!address || address->kind != RemoteUriKind::File || table.owner(uri) != setup_.id) {
        out = fail(ErrorCode::InvalidParams, "not a file of this plugin", "This address can't be played.");
        return out;
    }
    const Reply answer = ask_("source.open", wire::encode(wire::OpenSourceParams{std::string(uri)}), kOpenDeadline, cancel);
    if (!answer.result) {
        out = std::unexpected(answer.result.error());
        return out;
    }
    auto r = wire::decode<wire::OpenSourceResult>(*answer.result);
    const std::vector<std::string> hosts = stream_hosts();
    HttpSource http;
    std::string problem;
    if (!r) {
        problem = r.error().message;
    } else if (r->size == 0 || r->size > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        problem = "\"size\" isn't the size of a file";
    } else if (!r->http) {
        problem = "\"http\" is missing";
    } else {
        http = http_source(std::move(*r->http));
        if (const auto ok = check_http_source(http, hosts, setup_.allow_loopback_http); !ok) problem = ok.error().message;
    }
    if (!problem.empty()) {
        out = fail(ErrorCode::Internal, std::format("the answer to \"source.open\" can't be used: {}", problem), std::format("{} can't play this video.", name()));
        return out;
    }
    RemoteFileOptions o;
    o.stream_hosts = hosts;
    o.allow_loopback_http = setup_.allow_loopback_http;
    o.time_scale = setup_.time_scale;
    o.closing = setup_.closing;
    out->name = std::move(r->name);
    out->file = std::make_shared<RemoteFile>(std::string(uri), r->size, std::move(http),
                                             [self = shared_from_this()](const RenewRequest& q, const std::atomic<bool>* c) { return self->renew(q, c); }, std::move(o));
    return out;
}

Result<Renewal> RemoteProvider::renew(const RenewRequest& q, const std::atomic<bool>* cancel) {
    // The body is the server's and may be cut in the middle of a character.
    const wire::RenewParams params{q.uri, q.status, to_valid_utf8(q.body), q.attempt, q.retry_after_s};
    const Reply answer = ask_("source.renew", wire::encode(params), kOpenDeadline, cancel);
    Result<Renewal> out(std::in_place);
    if (!answer.running) {
        out->no_plugin = true;
        return out;
    }
    const auto broken = [&](std::string_view why) {
        out = fail(ErrorCode::Internal, std::format("the answer to \"source.renew\" can't be used: {}", why), std::format("{} can't play this video any more.", name()));
    };
    if (!answer.result) {
        out = std::unexpected(answer.result.error());
        return out;
    }
    auto r = wire::decode<wire::RenewResult>(*answer.result);
    if (!r) {
        broken(r.error().message);
    } else if (r->http.has_value() == r->retry_after_ms.has_value()) {
        broken("it needs either \"http\" or \"retry_after_ms\"");
    } else if (r->retry_after_ms) {
        out->retry_after = std::chrono::milliseconds(std::clamp<std::int64_t>(*r->retry_after_ms, 0, 30'000));
    } else {
        HttpSource http = http_source(std::move(*r->http));
        if (const auto ok = check_http_source(http, stream_hosts(), setup_.allow_loopback_http); !ok) {
            broken(ok.error().message);
        } else {
            out->http = std::move(http);
        }
    }
    return out;
}

std::optional<std::string> RemoteProvider::thumbnail(std::string_view uri, std::uint32_t max_dim) {
    std::optional<std::string> out;
    const Reply answer = ask_("source.thumbnail", wire::encode(wire::ThumbnailParams{std::string(uri), static_cast<int>(max_dim)}), kThumbnailDeadline, nullptr);
    if (!answer.result) return out;
    auto r = wire::decode<wire::ThumbnailResult>(*answer.result);
    if (!r || !r->http) return out;
    const HttpSource http = http_source(std::move(*r->http));
    const std::vector<std::string> hosts = stream_hosts();
    if (!check_http_source(http, hosts, setup_.allow_loopback_http)) return out;
    sdk::HttpRequest request;
    request.timeout_ms = 10'000;
    request.cancel = setup_.closing.get();
    std::string bytes;
    request.on_data = [&](std::string_view chunk) {
        bytes.append(chunk);
        return bytes.size() <= kMaxThumbnail;
    };
    const auto got = http_get(http, hosts, std::move(request), setup_.allow_loopback_http);
    if (got && got->status == 200 && !bytes.empty()) out = std::move(bytes);
    return out;
}

// --- RemoteSource -------------------------------------------------------------------------------

RemoteSource::RemoteSource(std::shared_ptr<RemoteProvider> provider, std::string root_uri, RemoteUri root)
    : provider_(std::move(provider)), root_uri_(std::move(root_uri)), root_(std::move(root)) {}

std::string RemoteSource::root_folder() const {
    if (!root_.id.empty() && root_.kind == RemoteUriKind::Folder) return root_.id;
    return provider_->root(root_uri_).folder;
}

std::string RemoteSource::display_name() const {
    std::string name = provider_->root(root_uri_).name;
    if (name.empty()) {
        const auto n = provider_->index().node(root_.space, root_folder());
        name = n ? n->name : provider_->name();
    }
    return name;
}

SourceAvailability RemoteSource::availability() const {
    switch (provider_->root(root_uri_).state) {
        case State::Ready:
        case State::Connecting: return SourceAvailability::Ready;  // what is in the mirror can be shown
        case State::Offline: return SourceAvailability::Offline;
        case State::NeedsSignIn: return SourceAvailability::NeedsSignIn;
        case State::Missing: break;
    }
    return SourceAvailability::Missing;
}

bool RemoteSource::remote_ready() const { return provider_->root(root_uri_).state == State::Ready; }
bool RemoteSource::allow_frame_grab() const { return remote_ready() && provider_->frame_grabs(); }
std::string RemoteSource::tooltip() const { return provider_->root(root_uri_).detail; }

std::optional<std::string> RemoteSource::folder_id(std::string_view folder) const {
    if (folder == root_uri_) return root_folder();
    const auto u = scheme_table().parse(folder);
    if (!u || u->scheme != root_.scheme || u->space != root_.space || u->kind != RemoteUriKind::Folder) return std::nullopt;
    return u->id;
}

std::optional<std::vector<Node>> RemoteSource::path(std::string_view folder) const {
    std::optional<std::vector<Node>> out;
    const auto id = folder_id(folder);
    const std::string top = root_folder();
    if (id && !top.empty()) out = provider_->index().path_to(root_.space, *id, top);
    return out;
}

bool RemoteSource::contains(std::string_view folder) const { return folder == root_uri_ || path(folder).has_value(); }

std::string RemoteSource::parent_folder(std::string_view folder) const {
    if (folder == root_uri_) return {};
    const auto way = path(folder);
    if (!way || way->empty()) return {};
    return way->size() == 1 ? root_uri_ : scheme_table().folder_uri(root_.scheme, root_.space, (*way)[1].id);
}

std::vector<LibrarySource::Crumb> RemoteSource::crumbs(std::string_view folder) const {
    std::vector<Crumb> out;
    std::vector<Node> way;
    if (folder != root_uri_) {
        auto found = path(folder);
        if (!found) return out;
        way = std::move(*found);
    }
    out.push_back({display_name(), root_uri_});
    for (auto it = way.rbegin(); it != way.rend(); ++it) out.push_back({it->name, scheme_table().folder_uri(root_.scheme, root_.space, it->id)});
    return out;
}

// Copies: a visitor runs the scanner's code and must not hold the mirror's lock.
std::vector<Node> RemoteSource::children(std::string_view id) const {
    std::vector<Node> out;
    if (id.empty()) return out;
    provider_->index().children(root_.space, id, [&](const Node& n) {
        out.push_back(n);
        return true;
    });
    return out;
}

void RemoteSource::list(std::string_view folder, EntryVisitor visit) {
    const auto id = folder_id(folder);
    if (!id) return;
    for (const Node& n : children(*id)) {
        SourceEntry e = entry_for(n);
        if (!visit(e)) return;
    }
}

void RemoteSource::walk(std::string_view folder, std::size_t budget, EntryVisitor visit) {
    const auto start = folder_id(folder);
    if (!start) return;
    std::size_t visited = 0;
    std::vector<std::string> stack{*start};
    std::set<std::string, std::less<>> seen{*start};  // folders can have several parents, or be in each other
    while (!stack.empty()) {
        const std::string id = std::move(stack.back());
        stack.pop_back();
        for (const Node& n : children(id)) {
            if (++visited > budget) return;
            SourceEntry e = entry_for(n);
            if (!visit(e)) return;
            if (n.kind == NodeKind::Folder && seen.insert(n.id).second) stack.push_back(n.id);
        }
    }
}

void RemoteSource::fill_details(SourceEntry& e) {
    if (const auto* n = static_cast<const Node*>(e.native)) fill(e, *n);
}

std::string RemoteSource::folder_of(const SourceEntry& e) const { return scheme_table().folder_uri(root_.scheme, root_.space, e.id); }
std::string RemoteSource::playback_uri(const SourceEntry& e) const { return scheme_table().file_uri(root_.scheme, root_.space, e.id); }
std::string RemoteSource::history_key(const SourceEntry& e) const { return scheme_table().history_key(playback_uri(e)).value_or(""); }

std::optional<Node> RemoteSource::file_node(std::string_view playback_uri) const {
    std::optional<Node> out;
    const auto u = scheme_table().parse(playback_uri);
    if (u && u->kind == RemoteUriKind::File && u->scheme == root_.scheme && u->space == root_.space) out = provider_->index().node(u->space, u->id);
    return out;
}

bool RemoteSource::serves(std::string_view playback_uri) const {
    const auto u = scheme_table().parse(playback_uri);
    return u && u->kind == RemoteUriKind::File && u->scheme == root_.scheme && u->space == root_.space;
}

std::optional<std::string> RemoteSource::parent_of_file(std::string_view playback_uri) const {
    const auto n = file_node(playback_uri);
    if (!n || n->parents.empty()) return std::nullopt;
    // The one in this folder, if there are several.
    const std::string top = root_folder();
    std::string parent = n->parents.front();
    if (!top.empty()) {
        if (const auto way = provider_->index().path_to(root_.space, n->id, top)) parent = way->size() > 1 ? (*way)[1].id : top;
    }
    return parent == top ? root_uri_ : scheme_table().folder_uri(root_.scheme, root_.space, parent);
}

bool RemoteSource::visit_file(std::string_view playback_uri, EntryVisitor visit) {
    const auto n = file_node(playback_uri);  // a removed file isn't in the mirror
    if (!n || n->kind != NodeKind::Video) return false;
    SourceEntry e = entry_for(*n);
    (void)visit(e);
    return true;
}

bool RemoteSource::visit_history_key(std::string_view key, EntryVisitor visit) {
    // Without a space in the key, any source whose mirror has the file can play it.
    const auto u = scheme_table().parse_history_key(key);
    if (!u || u->scheme != root_.scheme || (!u->space.empty() && u->space != root_.space)) return false;
    return visit_file(scheme_table().file_uri(root_.scheme, root_.space, u->id), visit);
}

std::unique_ptr<RangeReader> RemoteSource::open_range(std::string_view playback_uri) {
    std::unique_ptr<RangeReader> out;
    if (!serves(playback_uri) || !remote_ready()) return out;
    if (auto opened = provider_->open(playback_uri)) out = std::make_unique<RemoteRangeReader>(std::move(opened->file));
    return out;
}

std::optional<std::string> RemoteSource::thumbnail_bytes(std::string_view playback_uri, std::uint32_t max_dim) {
    const auto n = remote_ready() ? file_node(playback_uri) : std::nullopt;
    if (!n || !n->thumb) return std::nullopt;
    return provider_->thumbnail(playback_uri, max_dim);
}

std::optional<std::string> RemoteSource::sidecar_cover_bytes(std::string_view playback_uri) {
    std::optional<std::string> out;
    const auto n = remote_ready() ? file_node(playback_uri) : std::nullopt;
    if (!n || n->parents.empty()) return out;
    std::string pick;
    const std::string stem = stem_of(n->name);
    provider_->index().children(root_.space, n->parents.front(), [&](const Node& c) {
        if (c.kind != NodeKind::Image) return true;
        const std::string name = stem_of(c.name);
        const bool exact = name == stem;
        if (exact || (pick.empty() && (lower(name) == "cover" || lower(name) == "poster" || lower(name) == "folder"))) pick = c.id;
        return !exact;
    });
    if (pick.empty()) return out;
    const auto image = provider_->open(scheme_table().file_uri(root_.scheme, root_.space, pick));
    if (!image || image->file->size() > kMaxThumbnail) return out;
    std::string bytes;
    const auto r = image->file->fetch(0, image->file->size(), nullptr, [&](std::string_view chunk) {
        bytes.append(chunk);
        return true;
    });
    if (r) out = std::move(bytes);
    return out;
}

std::vector<std::string> sidecar_subtitles(const RemoteIndex& index, const RemoteUri& video) {
    std::vector<std::string> out;
    const auto n = index.node(video.space, video.id);
    if (!n) return out;
    const std::string stem = stem_of(n->name);
    for (const std::string& parent : n->parents) {
        index.children(video.space, parent, [&](const Node& c) {
            if (c.kind == NodeKind::Subtitle && c.name.starts_with(stem)) out.push_back(scheme_table().file_uri(video.scheme, video.space, c.id));
            return true;
        });
    }
    return out;
}

} // namespace mpvx::plugin
