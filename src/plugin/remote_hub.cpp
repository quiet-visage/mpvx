#include "plugin/remote_hub.hpp"

#include "mpvx/file_dialog.hpp"
#include "plugin/remote_stream.hpp"

#include <mpv/client.h>
#include <mpv/stream_cb.h>

#include <algorithm>
#include <format>
#include <utility>

namespace mpvx::plugin {

namespace {

constexpr std::size_t kMaxErrors = 100;

struct Cookie {
    RemoteStream stream;
    std::function<void(std::optional<Error>)> report;  // empty if nobody wants to know; nullopt: it works again
    bool failed{false};                                // as last reported
};

std::int64_t on_read(void* cookie, char* buf, std::uint64_t n) {
    auto& c = *static_cast<Cookie*>(cookie);
    const std::int64_t r = c.stream.read(buf, n);
    if (!c.report || (r < 0) == c.failed) return r;
    std::optional<Error> e;
    if (r < 0) {
        e = c.stream.error();
        if (!e || e->code == ErrorCode::Cancelled) return r;
    }
    c.failed = r < 0;
    c.report(std::move(e));
    return r;
}
std::int64_t on_seek(void* cookie, std::int64_t offset) {
    const std::int64_t r = static_cast<Cookie*>(cookie)->stream.seek(offset);
    return r < 0 ? static_cast<std::int64_t>(MPV_ERROR_GENERIC) : r;
}
std::int64_t on_size(void* cookie) { return static_cast<Cookie*>(cookie)->stream.size(); }
void on_close(void* cookie) { delete static_cast<Cookie*>(cookie); }
void on_cancel(void* cookie) { static_cast<Cookie*>(cookie)->stream.cancel(); }

} // namespace

RemoteHub::RemoteHub(Options options, Ask ask, std::function<void(const std::string&)> on_needed)
    : options_(std::move(options)), ask_(std::move(ask)), on_needed_(std::move(on_needed)) {}

std::shared_ptr<RemoteProvider> RemoteHub::provider(std::string_view plugin) {
    std::lock_guard lock(mu_);
    const auto it = providers_.find(plugin);
    std::shared_ptr<RemoteProvider>& p = it != providers_.end() ? it->second : providers_[std::string(plugin)];
    if (!p) {
        std::string id(plugin);
        p = std::make_shared<RemoteProvider>(RemoteProvider::Setup{id, options_.cache_dir / id, options_.allow_loopback_http, options_.time_scale, options_.metered, closed_},
                                             [this, id](std::string method, Json params, std::chrono::milliseconds deadline, const std::atomic<bool>* cancel) {
                                                 return ask_(id, std::move(method), std::move(params), deadline, cancel);
                                             });
    }
    return p;
}

std::shared_ptr<RemoteProvider> RemoteHub::provider_of(std::string_view uri) {
    const std::string_view scheme = uri.substr(0, uri.find(':'));
    const std::string_view owner = scheme_table().owner(uri);
    if (owner.empty() || std::ranges::contains(options_.foreign_schemes, std::string(scheme))) return nullptr;
    return provider(owner);
}

std::vector<std::shared_ptr<RemoteProvider>> RemoteHub::providers() const {
    std::lock_guard lock(mu_);
    std::vector<std::shared_ptr<RemoteProvider>> out;
    for (const auto& [id, p] : providers_) out.push_back(p);
    return out;
}

std::shared_ptr<LibrarySource> RemoteHub::make_source(std::string_view root_uri) {
    std::shared_ptr<LibrarySource> source;
    const auto root = scheme_table().parse(root_uri);
    if (!root || root->kind == RemoteUriKind::File) return source;
    const auto p = provider_of(root_uri);
    if (!p) return source;
    source = std::make_shared<RemoteSource>(p, std::string(root_uri), *root);
    on_needed_(p->id());
    return source;
}

Result<void> RemoteHub::register_schemes(mpv_handle* handle, bool is_player) {
    std::lock_guard lock(mu_);
    if (!handle || *closed_) return {};
    handles_.push_back(std::make_unique<Handle>(Handle{this, handle, is_player, {}}));
    return register_locked(*handles_.back());
}

Result<void> RemoteHub::schemes_changed() {
    std::lock_guard lock(mu_);
    Result<void> result;
    if (*closed_) return result;
    // Other handles may be gone. Whoever has one makes a new one when the schemes change.
    for (const auto& h : handles_) {
        if (!h->is_player) continue;
        if (auto r = register_locked(*h); !r) result = std::move(r);
    }
    return result;
}

Result<void> RemoteHub::register_locked(Handle& h) {
    Result<void> result;
    for (const SchemeRule& rule : scheme_table().rules()) {
        if (std::ranges::contains(options_.foreign_schemes, rule.scheme) || !h.schemes.insert(rule.scheme).second) continue;
        const int r = mpv_stream_cb_add_ro(h.mpv, rule.scheme.c_str(), &h, [](void* user, char* uri, mpv_stream_cb_info* info) {
            const Handle& handle = *static_cast<Handle*>(user);
            return handle.hub->open(uri, *info, handle);
        });
        if (r < 0) result = fail(ErrorCode::Internal, std::format("mpv can't open addresses starting with {}://: {}", rule.scheme, mpv_error_string(r)));
    }
    return result;
}

void RemoteHub::set_error(const std::string& uri, std::optional<Error> e) {
    std::lock_guard lock(mu_);
    if (!e) {
        errors_.erase(uri);
        return;
    }
    if (errors_.size() >= kMaxErrors) errors_.clear();
    errors_.insert_or_assign(uri, std::move(*e));
}

std::optional<Error> RemoteHub::last_stream_error(std::string_view uri) const {
    std::lock_guard lock(mu_);
    const auto it = errors_.find(uri);
    return it == errors_.end() ? std::nullopt : std::optional(it->second);
}

void RemoteHub::close() {
    *closed_ = true;
    std::lock_guard lock(mu_);  // schemes_changed() may be using the player's handle
}

// On a thread of mpv, which waits for the answer.
int RemoteHub::open(const std::string& uri, mpv_stream_cb_info& info, const Handle& h) {
    // A picture of the same video that can't be loaded says nothing about playing it.
    std::function<void(std::optional<Error>)> report;
    if (h.is_player) report = [this, uri](std::optional<Error> e) { set_error(uri, std::move(e)); };
    if (report) report(std::nullopt);
    const auto p = provider_of(uri);
    if (!p || *closed_) return MPV_ERROR_LOADING_FAILED;
    auto opened = p->open(uri, closed_.get());
    if (!opened) {
        if (report) report(std::move(opened).error());
        return MPV_ERROR_LOADING_FAILED;
    }
    if (h.is_player && !opened->name.empty() && !is_subtitle_file(opened->name)) {  // subtitles are opened during the video
        // For this file only, so the title bar never shows an address and the next file starts clean.
        const char* const name = opened->name.c_str();
        mpv_set_property_async(h.mpv, 0, "file-local-options/force-media-title", MPV_FORMAT_STRING, static_cast<void*>(const_cast<char**>(&name)));
    }
    info.cookie = new Cookie{RemoteStream(std::move(opened->file)), std::move(report)};
    info.read_fn = &on_read;
    info.seek_fn = &on_seek;
    info.size_fn = &on_size;
    info.close_fn = &on_close;
    info.cancel_fn = &on_cancel;
    return 0;
}

} // namespace mpvx::plugin
