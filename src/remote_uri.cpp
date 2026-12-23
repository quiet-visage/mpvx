#include "mpvx/remote_uri.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <utility>

namespace mpvx {

namespace {

constexpr std::string_view kSpace = "{space}";
constexpr std::string_view kId = "{id}";
constexpr std::size_t kMaxTemplateLength = 256;

// What mpvx and libmpv 0.41 handle themselves (its `protocol-list` property, names that fit
// [a-z][a-z0-9-]*), and ytdl:// of mpv's youtube-dl script. mpv also refuses to register a name it
// has, so a newer mpv's additions are still caught there. Sorted.
constexpr auto kReserved = std::to_array<std::string_view>({
    "amqp",      "appending", "archive", "async",        "av",           "avdevice", "bd",     "bluray", "br",
    "cache",     "cdda",      "concat",  "concatf",      "content",      "crypto",   "data",   "dav",    "davs",
    "dtls",      "dvb",       "dvd",     "dvdnav",       "edl",          "fd",       "fdclose", "ffmpeg",
    "ffrtmpcrypt", "ffrtmphttp", "file", "ftp",          "gopher",       "gophers",  "hex",    "http",   "httpproxy",
    "https",     "ipfs",      "ipns",    "lavf",         "memory",       "mf",       "mms",    "mmsh",   "mmshttp",
    "mmst",      "mpv",       "mpvx",    "null",         "pipe",         "rist",     "rtmp",   "rtmpe",  "rtmps",
    "rtmpt",     "rtmpte",    "rtmpts",  "rtp",          "rtsp",         "rtsps",    "sftp",   "shared", "slice",
    "smb",       "srt",       "srtp",    "subfile",      "tcp",          "tls",      "udp",    "udplite", "unix",
    "webdav",    "webdavs",   "ytdl",    "zmq",
});
static_assert(std::ranges::is_sorted(kReserved));

[[nodiscard]] constexpr bool is_id_char(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
           c == '~' || c == '-';
}

// [a-z][a-z0-9-]{1,31}
[[nodiscard]] constexpr bool is_scheme_name(std::string_view s) noexcept {
    if (s.size() < 2 || s.size() > 32 || s.front() < 'a' || s.front() > 'z') return false;
    return std::ranges::all_of(s, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

// Takes the next segment off a "/"-separated path; `more` is false after the last one.
[[nodiscard]] constexpr std::string_view next_segment(std::string_view& path, bool& more) noexcept {
    const auto slash = path.find('/');
    more = slash != std::string_view::npos;
    const std::string_view seg = path.substr(0, slash);
    path.remove_prefix(more ? slash + 1 : path.size());
    return seg;
}

// The part after "<scheme>://", or nullopt if `s` has another scheme.
[[nodiscard]] constexpr std::optional<std::string_view> after_scheme(std::string_view s, std::string_view scheme) noexcept {
    if (!s.starts_with(scheme)) return std::nullopt;
    s.remove_prefix(scheme.size());
    if (!s.starts_with("://")) return std::nullopt;
    return s.substr(3);
}

[[nodiscard]] bool is_template(std::string_view text, std::string_view scheme, bool needs_id) noexcept {
    if (text.size() > kMaxTemplateLength) return false;
    auto path = after_scheme(text, scheme);
    if (!path) return false;
    int spaces = 0;
    int ids = 0;
    for (bool more = true; more;) {
        const std::string_view seg = next_segment(*path, more);
        if (seg == kSpace) {
            ++spaces;
        } else if (seg == kId) {
            ++ids;
        } else if (!is_remote_id(seg)) {  // literal text follows the rules of an ID
            return false;
        }
    }
    return spaces == 1 && (needs_id ? ids == 1 : ids <= 1);
}

// Whether some address matches both templates.
[[nodiscard]] bool overlap(std::string_view a, std::string_view b) noexcept {
    a.remove_prefix(a.find("://") + 3);
    b.remove_prefix(b.find("://") + 3);
    for (bool more_a = true, more_b = true; more_a || more_b;) {
        if (more_a != more_b) return false;
        const std::string_view x = next_segment(a, more_a);
        const std::string_view y = next_segment(b, more_b);
        if (x != y && x.front() != '{' && y.front() != '{') return false;
    }
    return true;
}

[[nodiscard]] bool is_history_template(std::string_view text, std::string_view scheme) noexcept {
    if (text.size() > kMaxTemplateLength || !text.starts_with(scheme)) return false;
    text.remove_prefix(scheme.size());
    if (!text.starts_with(':')) return false;
    int spaces = 0;
    int ids = 0;
    while (!text.empty()) {
        if (text.starts_with(kSpace)) {
            ++spaces;
            text.remove_prefix(kSpace.size());
        } else if (text.starts_with(kId)) {
            ++ids;
            text.remove_prefix(kId.size());
        } else if (is_id_char(text.front()) || text.front() == ':') {
            text.remove_prefix(1);
        } else {
            return false;
        }
    }
    return ids == 1 && spaces <= 1;
}

struct Match {
    std::string_view space;
    std::string_view id;
};

// `path` and `form` are what follows "<scheme>://".
[[nodiscard]] std::optional<Match> match(std::string_view path, std::string_view form) noexcept {
    Match m;
    for (bool more_path = true, more_form = true; more_path || more_form;) {
        if (more_path != more_form) return std::nullopt;
        const std::string_view seg = next_segment(path, more_path);
        const std::string_view want = next_segment(form, more_form);
        if (want != kSpace && want != kId) {
            if (seg != want) return std::nullopt;
            continue;
        }
        if (!is_remote_id(seg)) return std::nullopt;
        (want == kSpace ? m.space : m.id) = seg;
    }
    return m;
}

[[nodiscard]] std::string fill_in(std::string_view text, std::string_view space, std::string_view id) {
    std::string out;
    while (!text.empty()) {
        if (text.starts_with(kSpace)) {
            out += space;
            text.remove_prefix(kSpace.size());
        } else if (text.starts_with(kId)) {
            out += id;
            text.remove_prefix(kId.size());
        } else {
            out += text.front();
            text.remove_prefix(1);
        }
    }
    return out;
}

struct Installed {
    std::mutex mutex;
    std::vector<std::unique_ptr<const SchemeTable>> tables;  // all of them: readers hold references
    std::atomic<const SchemeTable*> current{nullptr};

    Installed() { set(SchemeTable::builtin()); }

    void set(SchemeTable t) {
        std::lock_guard lock(mutex);
        tables.push_back(std::make_unique<const SchemeTable>(std::move(t)));
        current.store(tables.back().get(), std::memory_order_release);
    }
};

// Never destroyed: threads may still classify a path while the process exits.
[[nodiscard]] Installed& installed() {
    static Installed& i = *new Installed;
    return i;
}

} // namespace

bool is_remote_id(std::string_view s) noexcept {
    return !s.empty() && s.size() <= kMaxRemoteIdLength && s != "." && s != ".." && std::ranges::all_of(s, is_id_char);
}

bool is_reserved_scheme(std::string_view scheme) noexcept { return std::ranges::binary_search(kReserved, scheme); }

SchemeTable SchemeTable::builtin() {
    SchemeTable t;
    t.rules_.push_back({"gdrive",
                        "gdrive://{space}/file/{id}",
                        "gdrive://{space}/folder/{id}",
                        {"gdrive://{space}/root", "gdrive://{space}/drive/{id}", "gdrive://{space}/shared-with-me"},
                        "gdrive:{id}",
                        "gdrive"});
    return t;
}

std::expected<void, SchemeError> SchemeTable::add(SchemeRule rule) {
    if (!is_scheme_name(rule.scheme)) return std::unexpected(SchemeError::BadScheme);
    if (is_reserved_scheme(rule.scheme)) return std::unexpected(SchemeError::Reserved);
    const auto same = std::ranges::find(rules_, rule.scheme, &SchemeRule::scheme);
    if (same != rules_.end() && same->owner != rule.owner) return std::unexpected(SchemeError::Taken);

    if (rule.roots.size() > kMaxSchemeRoots) return std::unexpected(SchemeError::BadTemplate);
    std::vector<std::string_view> forms{rule.file, rule.folder};
    forms.insert(forms.end(), rule.roots.begin(), rule.roots.end());
    for (std::size_t i = 0; i < forms.size(); ++i) {
        if (!is_template(forms[i], rule.scheme, /*needs_id=*/i < 2)) return std::unexpected(SchemeError::BadTemplate);
        for (std::size_t j = 0; j < i; ++j) {
            if (overlap(forms[i], forms[j])) return std::unexpected(SchemeError::BadTemplate);
        }
    }
    if (!is_history_template(rule.history_key, rule.scheme)) return std::unexpected(SchemeError::BadHistoryKey);

    if (same != rules_.end()) {
        *same = std::move(rule);
    } else {
        rules_.push_back(std::move(rule));
    }
    return {};
}

bool SchemeTable::known_scheme(std::string_view uri) const noexcept {
    return std::ranges::any_of(rules_, [&](const SchemeRule& r) { return after_scheme(uri, r.scheme).has_value(); });
}

bool SchemeTable::known_prefix(std::string_view key) const noexcept {
    const auto colon = key.find(':');
    if (colon == std::string_view::npos) return false;
    return std::ranges::any_of(rules_, [&](const SchemeRule& r) { return key.substr(0, colon) == r.scheme; });
}

std::string_view SchemeTable::owner(std::string_view uri_or_key) const noexcept {
    const auto colon = uri_or_key.find(':');
    const auto rule = std::ranges::find_if(rules_, [&](const SchemeRule& r) { return colon != std::string_view::npos && uri_or_key.substr(0, colon) == r.scheme; });
    return rule == rules_.end() ? std::string_view() : std::string_view(rule->owner);
}

std::optional<RemoteUri> SchemeTable::parse(std::string_view uri) const {
    const auto r = std::ranges::find_if(rules_, [&](const SchemeRule& x) { return after_scheme(uri, x.scheme).has_value(); });
    if (r == rules_.end()) return std::nullopt;
    const std::size_t prefix = r->scheme.size() + 3;
    const std::string_view path = uri.substr(prefix);

    RemoteUriKind kind = RemoteUriKind::File;
    auto m = match(path, std::string_view(r->file).substr(prefix));
    if (!m) {
        kind = RemoteUriKind::Folder;
        m = match(path, std::string_view(r->folder).substr(prefix));
    }
    for (std::size_t i = 0; !m && i < r->roots.size(); ++i) {
        kind = RemoteUriKind::Root;
        m = match(path, std::string_view(r->roots[i]).substr(prefix));
    }
    if (!m) return std::nullopt;
    return RemoteUri{kind, r->scheme, std::string(m->space), std::string(m->id)};
}

bool SchemeTable::is_library_root(std::string_view uri) const {
    const auto u = parse(uri);
    return u && u->kind != RemoteUriKind::File;
}

std::optional<std::string> SchemeTable::history_key(std::string_view uri) const {
    const auto u = parse(uri);
    if (!u || u->kind != RemoteUriKind::File) return std::nullopt;
    return fill_in(std::ranges::find(rules_, u->scheme, &SchemeRule::scheme)->history_key, u->space, u->id);
}

std::optional<RemoteUri> SchemeTable::parse_history_key(std::string_view key) const {
    const auto rule = std::ranges::find(rules_, key.substr(0, key.find(':')), &SchemeRule::scheme);
    if (rule == rules_.end()) return std::nullopt;
    const std::string_view form = rule->history_key;
    const auto id_at = form.find(kId), space_at = form.find(kSpace);
    const bool with_space = space_at != std::string_view::npos;
    const auto first = std::min(id_at, space_at);
    const auto last = with_space ? std::max(id_at, space_at) : first;
    const std::string_view before = form.substr(0, first);
    const std::string_view after = form.substr(form.find('}', last) + 1);
    if (key.size() < before.size() + after.size() || !key.starts_with(before) || !key.ends_with(after)) return std::nullopt;
    key = key.substr(before.size(), key.size() - before.size() - after.size());
    if (!with_space) {
        if (!is_remote_id(key)) return std::nullopt;
        return RemoteUri{RemoteUriKind::File, rule->scheme, {}, std::string(key)};
    }
    // The text between the two can also occur in an ID: the first place where both are valid counts.
    const auto middle_at = form.find('}', first) + 1;
    const std::string_view middle = form.substr(middle_at, last - middle_at);
    for (auto at = key.find(middle, 1); !middle.empty() && at != std::string_view::npos; at = key.find(middle, at + 1)) {
        const std::string_view a = key.substr(0, at), b = key.substr(at + middle.size());
        if (!is_remote_id(a) || !is_remote_id(b)) continue;
        return RemoteUri{RemoteUriKind::File, rule->scheme, std::string(space_at < id_at ? a : b), std::string(space_at < id_at ? b : a)};
    }
    return std::nullopt;
}

std::string SchemeTable::file_uri(std::string_view scheme, std::string_view space, std::string_view id) const {
    const auto rule = std::ranges::find(rules_, scheme, &SchemeRule::scheme);
    return rule == rules_.end() ? std::string() : fill_in(rule->file, space, id);
}

std::string SchemeTable::folder_uri(std::string_view scheme, std::string_view space, std::string_view id) const {
    const auto rule = std::ranges::find(rules_, scheme, &SchemeRule::scheme);
    return rule == rules_.end() ? std::string() : fill_in(rule->folder, space, id);
}

bool is_unclaimed_remote_uri(std::string_view uri) noexcept {
    const auto sep = uri.find("://");
    if (sep == std::string_view::npos) return false;
    const std::string_view scheme = uri.substr(0, sep);
    if (!is_scheme_name(scheme) || is_reserved_scheme(scheme) || scheme_table().known_scheme(uri)) return false;
    std::string_view path = uri.substr(sep + 3);
    for (bool more = true; more;) {
        if (!is_remote_id(next_segment(path, more))) return false;
    }
    return true;
}

bool is_unclaimed_history_key(std::string_view key) noexcept {
    const auto colon = key.find(':');
    if (colon == std::string_view::npos || colon + 1 == key.size()) return false;
    if (!is_scheme_name(key.substr(0, colon)) || is_reserved_scheme(key.substr(0, colon)) || scheme_table().known_prefix(key)) return false;
    return std::ranges::all_of(key.substr(colon + 1), [](char c) { return is_id_char(c) || c == ':'; });
}

const SchemeTable& scheme_table() noexcept { return *installed().current.load(std::memory_order_acquire); }

void install_scheme_table(SchemeTable table) { installed().set(std::move(table)); }

} // namespace mpvx
