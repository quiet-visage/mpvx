#include "plugin/manifest.hpp"

#include "sdk/json.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <set>
#include <utility>

// JSON shapes. Not in an unnamed namespace: clang can't reflect on types without linkage.
namespace mpvx::plugin::manifest_json {

// Every member as raw text, so that an error can name the field.
struct RawManifest {
    glz::raw_json manifest, id, name, version, description, author, license, homepage, protocol, run, activation,
        permissions, schemes, stream_hosts, auth_hosts, links, settings, commands;
};
struct RawRun {
    glz::raw_json runtime, entry, min_version;
};
struct RawScheme {
    glz::raw_json scheme, file, folder, roots, history_key;
};
struct RawSetting {
    glz::raw_json key, kind, label, help, group, fallback, options, min, max, step, placeholder, max_length, command;
};
struct RawOption {
    glz::raw_json value, label;
};
struct RawCommand {
    glz::raw_json id, label, contexts, shortcut;
};

} // namespace mpvx::plugin::manifest_json

template <>
struct glz::meta<mpvx::plugin::manifest_json::RawSetting> {
    static constexpr std::string_view rename_key(std::string_view member) {
        return member == "fallback" ? "default" : member;  // a C++ keyword
    }
};

namespace mpvx::plugin {

using namespace manifest_json;

namespace {

namespace json = sdk::json;

constexpr std::size_t kMaxSchemes = 4;
constexpr std::size_t kMaxHosts = 32;
constexpr std::size_t kMaxSettings = 64;
constexpr std::size_t kMaxCommands = 64;
constexpr std::size_t kMaxChecklist = 5000;  // the videos of a playlist

constexpr auto kPermissionNames = std::to_array<std::pair<Permission, std::string_view>>({
    {Permission::PlayerObserve, "player.observe"},
    {Permission::PlayerPaths, "player.paths"},
    {Permission::PlayerControl, "player.control"},
    {Permission::PlayerOpenUri, "player.open_uri"},
    {Permission::PlayerYtdl, "player.ytdl"},
    {Permission::PlayerReadFile, "player.read_file"},
    {Permission::PlayerAddSubtitles, "player.add_subtitles"},
    {Permission::LibraryRead, "library.read"},
    {Permission::PlaylistsWrite, "playlists.write"},
    {Permission::HistoryWrite, "history.write"},
    {Permission::LibraryProvide, "library.provide"},
    {Permission::Network, "network"},
    {Permission::Secrets, "secrets"},
    {Permission::SignIn, "sign_in"},
    {Permission::Notifications, "notifications"},
    {Permission::BrowserCookies, "browser_cookies"},
});

[[nodiscard]] std::size_t char_count(std::string_view s) noexcept {
    return static_cast<std::size_t>(std::ranges::count_if(s, [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
}

[[nodiscard]] bool has_control(std::string_view s) noexcept {
    return std::ranges::any_of(s, [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return u < 0x20 || u == 0x7f;
    });
}

// A character that shows nothing, or changes how others look. Not the joiners and direction marks that
// some languages need.
[[nodiscard]] bool is_hidden(char32_t c) noexcept {
    return (c >= 0x80 && c <= 0x9F) || c == 0x200B || (c >= 0x2028 && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || c == 0xFEFF ||
           (c >= 0xFFF9 && c <= 0xFFFB) || (c >= 0xE0000 && c <= 0xE0FFF);
}
[[nodiscard]] bool is_blank(char32_t c) noexcept {
    return c == ' ' || c == 0xA0 || c == 0xAD || c == 0x115F || c == 0x1160 || c == 0x1680 || (c >= 0x2000 && c <= 0x200F) || c == 0x202F || c == 0x205F ||
           c == 0x2800 || c == 0x3000 || c == 0x3164 || c == 0xFFA0;
}
// Whether somebody can read it as what it is. For the names in front of which dialogs are shown (§17), not for the
// titles of videos.
[[nodiscard]] bool is_readable(std::string_view s) noexcept {
    bool seen = false;
    for (std::size_t i = 0; i < s.size();) {
        const auto lead = static_cast<unsigned char>(s[i]);
        const std::size_t length = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
        char32_t c = length == 1 ? lead : lead & (0xFFu >> (length + 1));
        for (std::size_t k = 1; k < length && i + k < s.size(); ++k) c = (c << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3Fu);
        if (is_hidden(c)) return false;
        seen = seen || !is_blank(c);
        i += length;
    }
    return seen;
}

// `first` [a-z], then `rest`: [a-z0-9] and one extra character.
[[nodiscard]] bool is_name(std::string_view s, std::size_t min, std::size_t max, char extra) noexcept {
    if (s.size() < min || s.size() > max || s.front() < 'a' || s.front() > 'z') return false;
    return std::ranges::all_of(s, [&](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == extra; });
}

[[nodiscard]] bool is_digits(std::string_view s) noexcept {
    return !s.empty() && std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; });
}

// "https://<host>/…", or without the path if `path_optional`.
[[nodiscard]] bool is_https_url(std::string_view s, bool path_optional) noexcept {
    constexpr std::string_view kHttps = "https://";
    if (!s.starts_with(kHttps) || s.size() > 2048 || has_control(s) || s.contains(' ')) return false;
    s.remove_prefix(kHttps.size());
    const auto slash = s.find('/');
    if (slash == std::string_view::npos && !path_optional) return false;
    return is_host_name(s.substr(0, slash));
}

[[nodiscard]] bool is_relative_path(std::string_view s) noexcept {
    if (s.empty() || s.size() > 1024 || has_control(s)) return false;
    for (bool more = true; more;) {
        const auto slash = s.find('/');
        more = slash != std::string_view::npos;
        const std::string_view part = s.substr(0, slash);
        if (part.empty() || part == "." || part == "..") return false;
        s.remove_prefix(more ? slash + 1 : s.size());
    }
    return true;
}

// Reads fields. What can't be read is a default from then on, so only the first problem of each
// field is remembered.
class Reader {
public:
    [[nodiscard]] std::vector<ManifestError> take_errors() { return std::move(errors_); }
    // Compared before and after reading some fields: whether they can be used.
    [[nodiscard]] std::size_t failures() const noexcept { return failures_; }

    void fail(std::string field, std::string message) {
        ++failures_;
        if (std::ranges::find(errors_, field, &ManifestError::field) != errors_.end()) return;
        errors_.push_back({std::move(field), std::move(message)});
    }
    void check(bool good, std::string_view field, std::string_view message) {
        if (!good) fail(std::string(field), std::string(message));
    }

    template <class T>
    [[nodiscard]] T required(const glz::raw_json& raw, std::string_view field) {
        if (raw.str.empty()) fail(std::string(field), "is missing");
        return optional<T>(raw, field);
    }
    template <class T>
    [[nodiscard]] T optional(const glz::raw_json& raw, std::string_view field, T value = {}) {
        if (raw.str.empty()) return value;
        T read{};
        if (json::read_into<json::kStrictRead>(read, raw.str)) {
            fail(std::string(field), "has the wrong type");
        } else {
            value = std::move(read);
        }
        return value;
    }

    // Text shown to the user: 1 to `max` characters unless it may be absent.
    [[nodiscard]] std::string text(const glz::raw_json& raw, std::string_view field, std::size_t max, bool needed) {
        auto s = needed ? required<std::string>(raw, field) : optional<std::string>(raw, field);
        if (raw.str.empty()) return s;
        check(!s.empty(), field, "is empty");
        check(char_count(s) <= max, field, std::format("is longer than {} characters", max));
        check(!has_control(s), field, "contains control characters");
        return s;
    }

private:
    std::vector<ManifestError> errors_;
    std::size_t failures_{0};
};

void read_hosts(Reader& r, const glz::raw_json& raw, std::string_view field, std::vector<std::string>& out) {
    out = r.optional<std::vector<std::string>>(raw, field);
    r.check(out.size() <= kMaxHosts, field, "has more than 32 entries");
    for (const std::string& h : out) {
        if (!is_host_pattern(h)) r.fail(std::string(field), std::format("\"{}\" is not an allowed host name", h));
    }
}

void read_schemes(Reader& r, const glz::raw_json& raw, const std::string& owner, std::vector<SchemeRule>& out) {
    const auto list = r.optional<std::vector<RawScheme>>(raw, "schemes");
    r.check(list.size() <= kMaxSchemes, "schemes", "has more than 4 entries");
    SchemeTable table;
    for (const RawScheme& s : list) {
        const auto before = r.failures();
        SchemeRule rule;
        rule.scheme = r.required<std::string>(s.scheme, "schemes.scheme");
        rule.file = r.required<std::string>(s.file, "schemes.file");
        rule.folder = r.required<std::string>(s.folder, "schemes.folder");
        rule.roots = r.optional<std::vector<std::string>>(s.roots, "schemes.roots");
        rule.history_key = r.required<std::string>(s.history_key, "schemes.history_key");
        rule.owner = owner;
        if (r.failures() != before) continue;
        r.check(std::ranges::find(out, rule.scheme, &SchemeRule::scheme) == out.end(), "schemes.scheme", "is listed twice");
        if (const auto added = table.add(rule); !added) {
            switch (added.error()) {
                case SchemeError::BadScheme:
                    r.fail("schemes.scheme", std::format("\"{}\" is not a valid scheme name", rule.scheme));
                    break;
                case SchemeError::Reserved:
                    r.fail("schemes.scheme", std::format("\"{}\" is reserved", rule.scheme));
                    break;
                case SchemeError::BadTemplate:
                    r.fail("schemes", "file, folder and roots must be different addresses made of {space}, {id} and plain text");
                    break;
                case SchemeError::BadHistoryKey:
                    r.fail("schemes.history_key", std::format("must start with \"{}:\" and contain {{id}} once", rule.scheme));
                    break;
                case SchemeError::Taken:  // one owner here
                    break;
            }
        }
        out.push_back(std::move(rule));
    }
}

void read_commands(Reader& r, const glz::raw_json& raw, std::vector<PluginCommand>& out) {
    const auto list = r.optional<std::vector<RawCommand>>(raw, "commands");
    r.check(list.size() <= kMaxCommands, "commands", "has more than 64 entries");
    std::set<std::string> seen;
    for (const RawCommand& c : list) {
        const auto before = r.failures();
        PluginCommand cmd;
        cmd.id = r.required<std::string>(c.id, "commands.id");
        cmd.label = r.text(c.label, "commands.label", 64, true);
        cmd.contexts = r.optional<std::vector<std::string>>(c.contexts, "commands.contexts");
        cmd.shortcut = r.optional<std::string>(c.shortcut, "commands.shortcut");
        if (r.failures() != before) continue;
        r.check(is_command_id(cmd.id), "commands.id", "must match [a-z][a-z0-9-]{0,23}");
        r.check(seen.insert(cmd.id).second, "commands.id", std::format("\"{}\" is listed twice", cmd.id));
        r.check(cmd.shortcut.size() <= 64 && !has_control(cmd.shortcut), "commands.shortcut", "is not a shortcut");
        // Contexts of a newer mpvx don't stop the plugin; the command just doesn't show up there.
        std::erase_if(cmd.contexts, [](const std::string& x) { return x != "player" && x != "item" && x != "link" && x != "global"; });
        out.push_back(std::move(cmd));
    }
}

[[nodiscard]] std::optional<PluginSettingKind> setting_kind(std::string_view s) noexcept {
    constexpr auto kKinds = std::to_array<std::pair<std::string_view, PluginSettingKind>>({
        {"toggle", PluginSettingKind::Toggle},
        {"choice", PluginSettingKind::Choice},
        {"number", PluginSettingKind::Number},
        {"text", PluginSettingKind::Text},
        {"folder", PluginSettingKind::Folder},
        {"executable", PluginSettingKind::Executable},
        {"button", PluginSettingKind::Button},
    });
    const auto it = std::ranges::find(kKinds, s, &std::pair<std::string_view, PluginSettingKind>::first);
    if (it == kKinds.end()) return std::nullopt;
    return it->second;
}

void read_setting(Reader& r, const RawSetting& raw, PluginSetting& s) {
    const auto before = r.failures();
    s.key = r.required<std::string>(raw.key, "settings.key");
    const auto kind_name = r.required<std::string>(raw.kind, "settings.kind");
    s.label = r.text(raw.label, "settings.label", 64, true);
    s.help = r.text(raw.help, "settings.help", 300, false);
    s.group = r.text(raw.group, "settings.group", 64, false);
    if (r.failures() != before) return;
    r.check(is_name(s.key, 1, 32, '_'), "settings.key", "must match [a-z][a-z0-9_]{0,31}");
    r.check(s.key != "enabled", "settings.key", "\"enabled\" is reserved");
    const auto kind = setting_kind(kind_name);
    if (!kind) return r.fail("settings.kind", std::format("\"{}\" is not a known kind", kind_name));
    s.kind = *kind;

    // The value the setting has until the user changes it.
    const std::string field = std::format("settings.{}.default", s.key);
    switch (s.kind) {
        case PluginSettingKind::Toggle:
            s.fallback = r.required<bool>(raw.fallback, field);
            break;
        case PluginSettingKind::Choice: {
            const auto options = r.required<std::vector<RawOption>>(raw.options, "settings.options");
            r.check(options.size() >= 2 && options.size() <= 32, "settings.options", "needs 2 to 32 options");
            for (const RawOption& o : options) {
                PluginSettingOption opt;
                opt.value = r.text(o.value, "settings.options.value", 64, true);
                opt.label = r.text(o.label, "settings.options.label", 64, true);
                r.check(std::ranges::find(s.options, opt.value, &PluginSettingOption::value) == s.options.end(),
                        "settings.options.value", "is listed twice");
                s.options.push_back(std::move(opt));
            }
            const auto value = r.required<std::string>(raw.fallback, field);
            r.check(std::ranges::find(s.options, value, &PluginSettingOption::value) != s.options.end(), field, "is not one of the options");
            s.fallback = value;
            break;
        }
        case PluginSettingKind::Number: {
            s.min = r.required<double>(raw.min, "settings.min");
            s.max = r.required<double>(raw.max, "settings.max");
            s.step = r.required<double>(raw.step, "settings.step");
            const auto value = r.required<double>(raw.fallback, field);
            r.check(s.min < s.max, "settings.min", "must be below max");
            r.check(s.step > 0, "settings.step", "must be above 0");
            r.check(value >= s.min && value <= s.max, field, "is not between min and max");
            s.fallback = value;
            break;
        }
        case PluginSettingKind::Text: {
            s.placeholder = r.text(raw.placeholder, "settings.placeholder", 64, false);
            const auto length = r.optional<std::uint32_t>(raw.max_length, "settings.max_length", PluginSetting::kMaxTextSetting);
            r.check(length >= 1 && length <= PluginSetting::kMaxTextSetting, "settings.max_length", "must be 1 to 4096");
            s.max_length = length;
            const auto value = r.required<std::string>(raw.fallback, field);
            r.check(value.size() <= s.max_length && !has_control(value), field, "is not a valid value");
            s.fallback = value;
            break;
        }
        case PluginSettingKind::Folder:
        case PluginSettingKind::Executable:
            // It would give access to a path the user never chose.
            r.check(raw.fallback.str.empty(), field, "is not allowed for this kind");
            s.fallback = std::string();
            break;
        case PluginSettingKind::Button:
            s.command = r.required<std::string>(raw.command, "settings.command");
            s.fallback = std::string();
            break;
    }
}

void read_settings(Reader& r, const glz::raw_json& raw, Manifest& m) {
    const auto list = r.optional<std::vector<RawSetting>>(raw, "settings");
    r.check(list.size() <= kMaxSettings, "settings", "has more than 64 entries");
    std::set<std::string> seen;
    for (const RawSetting& item : list) {
        const auto before = r.failures();
        PluginSetting s;
        read_setting(r, item, s);
        if (r.failures() != before) continue;
        r.check(seen.insert(s.key).second, "settings.key", std::format("\"{}\" is listed twice", s.key));
        if (s.kind == PluginSettingKind::Button) {
            r.check(std::ranges::find(m.commands, s.command, &PluginCommand::id) != m.commands.end(), "settings.command",
                    "is not one of the plugin's commands");
        }
        m.settings.push_back(std::move(s));
    }
}

// {"key", "kind": "checklist", "label", "options": [{"value", "label"}], "default"?: [values]}
void read_checklist(Reader& r, const RawSetting& raw, FormField& f) {
    PluginSetting& s = f.setting;
    f.checklist = true;
    s.key = r.required<std::string>(raw.key, "fields.key");
    r.check(is_name(s.key, 1, 32, '_'), "fields.key", "must match [a-z][a-z0-9_]{0,31}");
    s.label = r.text(raw.label, "fields.label", 64, true);
    s.help = r.text(raw.help, "fields.help", 300, false);
    s.group = r.text(raw.group, "fields.group", 64, false);
    const auto options = r.required<std::vector<RawOption>>(raw.options, "fields.options");
    r.check(!options.empty() && options.size() <= kMaxChecklist, "fields.options", std::format("needs 1 to {} options", kMaxChecklist));
    std::set<std::string> values;
    for (const RawOption& o : options) {
        PluginSettingOption opt{r.text(o.value, "fields.options.value", 256, true), r.text(o.label, "fields.options.label", 300, true)};
        r.check(values.insert(opt.value).second, "fields.options.value", "is listed twice");
        s.options.push_back(std::move(opt));
    }
    f.checked = r.optional<std::vector<std::string>>(raw.fallback, "fields.default");
    r.check(std::ranges::all_of(f.checked, [&](const std::string& v) { return values.contains(v); }), "fields.default", "is not one of the options");
}

void read_run(Reader& r, const glz::raw_json& raw, Manifest& m) {
    const auto before = r.failures();
    const auto run = r.required<RawRun>(raw, "run");
    const auto runtime = r.required<std::string>(run.runtime, "run.runtime");
    m.entry = r.required<std::string>(run.entry, "run.entry");
    m.min_version = r.optional<std::string>(run.min_version, "run.min_version");
    if (r.failures() != before) return;
    if (runtime == "native") {
        m.runtime = Manifest::Runtime::Native;
    } else if (runtime == "python3") {
        m.runtime = Manifest::Runtime::Python3;
    } else {
        r.fail("run.runtime", std::format("this version of mpvx can't run \"{}\" plugins", runtime));
    }
    r.check(is_relative_path(m.entry), "run.entry", "must be a path inside the plugin's folder");
    if (m.min_version.empty()) return;
    std::string_view rest = m.min_version;
    int parts = 0;
    for (bool more = true; more; ++parts) {
        const auto dot = rest.find('.');
        more = dot != std::string_view::npos;
        r.check(is_digits(rest.substr(0, dot)) && rest.substr(0, dot).size() <= 4, "run.min_version", "is not a version");
        rest.remove_prefix(more ? dot + 1 : rest.size());
    }
    r.check(parts <= 3, "run.min_version", "is not a version");
}

struct Version {
    std::array<std::string_view, 3> core;
    std::string_view pre;  // "" = a release
};

// One dot-separated identifier list after '-' or '+'.
[[nodiscard]] bool valid_identifiers(std::string_view s, bool no_leading_zero) noexcept {
    for (bool more = true; more;) {
        const auto dot = s.find('.');
        more = dot != std::string_view::npos;
        const std::string_view id = s.substr(0, dot);
        if (id.empty()) return false;
        if (!std::ranges::all_of(id, [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-';
            })) {
            return false;
        }
        if (no_leading_zero && is_digits(id) && id.size() > 1 && id.front() == '0') return false;
        s.remove_prefix(more ? dot + 1 : s.size());
    }
    return true;
}

[[nodiscard]] std::optional<Version> parse_version(std::string_view s) noexcept {
    if (s.size() > 256) return std::nullopt;
    Version v;
    if (const auto plus = s.find('+'); plus != std::string_view::npos) {
        if (!valid_identifiers(s.substr(plus + 1), false)) return std::nullopt;
        s = s.substr(0, plus);
    }
    if (const auto dash = s.find('-'); dash != std::string_view::npos) {
        v.pre = s.substr(dash + 1);
        if (!valid_identifiers(v.pre, true)) return std::nullopt;
        s = s.substr(0, dash);
    }
    for (std::size_t i = 0; i < 3; ++i) {
        const auto dot = s.find('.');
        if ((dot == std::string_view::npos) != (i == 2)) return std::nullopt;
        v.core[i] = s.substr(0, dot);
        if (!is_digits(v.core[i]) || (v.core[i].size() > 1 && v.core[i].front() == '0')) return std::nullopt;
        s.remove_prefix(i == 2 ? s.size() : dot + 1);
    }
    return v;
}

// Numbers of any length, without leading zeros.
[[nodiscard]] int compare_numbers(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
    return a.compare(b);
}

[[nodiscard]] int compare_pre(std::string_view a, std::string_view b) noexcept {
    if (a.empty() || b.empty()) return static_cast<int>(a.empty()) - static_cast<int>(b.empty());  // a release is newer
    while (!a.empty() && !b.empty()) {
        const std::string_view x = a.substr(0, a.find('.'));
        const std::string_view y = b.substr(0, b.find('.'));
        const bool nx = is_digits(x);
        const bool ny = is_digits(y);
        const int c = nx && ny ? compare_numbers(x, y) : nx != ny ? (nx ? -1 : 1) : x.compare(y);
        if (c != 0) return c;
        a.remove_prefix(std::min(a.size(), x.size() + 1));
        b.remove_prefix(std::min(b.size(), y.size() + 1));
    }
    return static_cast<int>(!a.empty()) - static_cast<int>(!b.empty());  // more identifiers are newer
}

// Returns what went wrong, or "".
[[nodiscard]] std::string read_manifest_file(const std::filesystem::path& path, std::string& text) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return std::format("{} can't be read", path.string());
    struct stat st{};
    const bool regular = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    while (regular && text.size() <= kMaxManifestBytes) {
        std::array<char, 16384> buf;
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n <= 0) break;
        text.append(buf.data(), static_cast<std::size_t>(n));
    }
    ::close(fd);
    return regular ? std::string() : std::format("{} is not a file", path.string());
}

// What is wrong with run.entry, or "".
[[nodiscard]] std::string entry_problem(const std::filesystem::path& folder, const Manifest& m) {
    struct stat st{};
    std::filesystem::path entry = folder;
    for (const auto& part : std::filesystem::path(m.entry)) {
        entry /= part;
        if (::lstat(entry.c_str(), &st) != 0) return std::format("{} doesn't exist", m.entry);
        if (S_ISLNK(st.st_mode)) return "must not be, or go through, a symbolic link";
    }
    if (!S_ISREG(st.st_mode)) return std::format("{} is not a file", m.entry);
    if (m.runtime == Manifest::Runtime::Native && ::access(entry.c_str(), X_OK) != 0) return std::format("{} is not executable", m.entry);
    return {};
}

} // namespace

std::optional<Permission> permission_from(std::string_view name) noexcept {
    const auto it = std::ranges::find(kPermissionNames, name, &std::pair<Permission, std::string_view>::second);
    if (it == kPermissionNames.end()) return std::nullopt;
    return it->first;
}

std::string_view permission_name(Permission p) noexcept {
    const auto it = std::ranges::find(kPermissionNames, p, &std::pair<Permission, std::string_view>::first);
    return it == kPermissionNames.end() ? std::string_view{} : it->second;
}

bool Manifest::has(Permission p) const noexcept { return std::ranges::contains(permissions, p); }
bool Manifest::activates_on(std::string_view what) const noexcept { return std::ranges::contains(activation, what); }

bool is_command_id(std::string_view s) noexcept { return is_name(s, 1, 24, '-'); }

bool is_plugin_id(std::string_view s) noexcept { return is_name(s, 2, 32, '-'); }

bool is_host_name(std::string_view s) noexcept {
    if (s.size() > 253) return false;
    int labels = 0;
    std::string_view label;
    for (bool more = true; more; ++labels) {
        const auto dot = s.find('.');
        more = dot != std::string_view::npos;
        label = s.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
        if (!std::ranges::all_of(label, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; })) return false;
        s.remove_prefix(more ? dot + 1 : s.size());
    }
    // An all-digit (or 0x…) last label is how URL parsers recognize an IPv4 address.
    return labels >= 2 && label != "localhost" && !is_digits(label) && !label.starts_with("0x");
}

bool is_host_pattern(std::string_view s) noexcept {
    if (s.starts_with("*.")) s.remove_prefix(2);
    return is_host_name(s);
}

bool host_matches(std::string_view host, const std::vector<std::string>& patterns) {
    std::string h(host);
    std::ranges::transform(h, h.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    if (!is_host_name(h)) return false;
    return std::ranges::any_of(patterns, [&](std::string_view p) {
        if (!p.starts_with("*.")) return h == p;
        p.remove_prefix(1);  // ".example.com"
        return h.size() > p.size() && h.ends_with(p);
    });
}

std::expected<std::vector<FormField>, ManifestError> parse_form(std::string_view json) {
    Reader r;
    std::vector<FormField> fields;
    const auto raw_fields = r.required<std::vector<RawSetting>>(glz::raw_json(std::string(json)), "fields");
    r.check(!raw_fields.empty() && raw_fields.size() <= kMaxSettings, "fields", "needs 1 to 64 entries");
    std::set<std::string> seen;
    for (const RawSetting& raw : raw_fields) {
        const auto before = r.failures();
        FormField f;
        if (r.required<std::string>(raw.kind, "fields.kind") == "checklist") {
            read_checklist(r, raw, f);
        } else {
            read_setting(r, raw, f.setting);
            const PluginSettingKind kind = f.setting.kind;
            r.check(kind != PluginSettingKind::Folder && kind != PluginSettingKind::Executable && kind != PluginSettingKind::Button, "fields.kind",
                    "can't be a folder, a program or a button");
        }
        if (r.failures() != before) continue;
        r.check(seen.insert(f.setting.key).second, "fields.key", std::format("\"{}\" is listed twice", f.setting.key));
        fields.push_back(std::move(f));
    }
    std::expected<std::vector<FormField>, ManifestError> result(std::move(fields));
    if (auto errors = r.take_errors(); !errors.empty()) result = std::unexpected(std::move(errors.front()));
    return result;
}

std::optional<int> compare_versions(std::string_view a, std::string_view b) {
    const auto x = parse_version(a);
    const auto y = parse_version(b);
    if (!x || !y) return std::nullopt;
    for (std::size_t i = 0; i < 3; ++i) {
        if (const int c = compare_numbers(x->core[i], y->core[i]); c != 0) return c;
    }
    return compare_pre(x->pre, y->pre);
}

namespace {

// Everything that is wrong with it.
[[nodiscard]] std::vector<ManifestError> read_manifest(std::string_view text, Manifest& m) {
    Reader r;
    RawManifest raw;
    if (text.size() > kMaxManifestBytes) {
        r.fail("", "the file is larger than 256 KiB");
        return r.take_errors();
    }
    if (const auto ec = json::read_into<json::kStrictRead>(raw, text)) {
        r.fail("", std::format("not valid JSON: {} at byte {}", glz::format_error(ec.ec), ec.count));
        return r.take_errors();
    }
    m.manifest = r.optional<int>(raw.manifest, "manifest", 1);
    r.check(m.manifest >= 1, "manifest", "must be 1");
    m.id = r.required<std::string>(raw.id, "id");
    r.check(is_plugin_id(m.id), "id", "must match [a-z][a-z0-9-]{1,31}");
    r.check(!m.id.starts_with("mpvx"), "id", "names starting with \"mpvx\" are reserved");
    m.name = r.text(raw.name, "name", 64, true);
    r.check(is_readable(m.name), "name", "is blank, or has characters that can't be seen");
    std::string plain = m.name;
    for (char& c : plain) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    std::erase(plain, ' ');
    r.check(!plain.starts_with("mpvx"), "name", "names starting with \"mpvx\" are reserved");
    m.version = r.required<std::string>(raw.version, "version");
    r.check(parse_version(m.version).has_value(), "version", "is not a semantic version, such as 1.0.0");
    m.description = r.text(raw.description, "description", 300, false);
    m.author = r.text(raw.author, "author", 64, false);
    r.check(m.author.empty() || is_readable(m.author), "author", "is blank, or has characters that can't be seen");
    r.check(!m.author.contains(" · "), "author", "can't contain \" · \"");  // after that, mpvx names the repository
    m.license = r.text(raw.license, "license", 64, false);
    m.homepage = r.optional<std::string>(raw.homepage, "homepage");
    r.check(m.homepage.empty() || (is_https_url(m.homepage, true) && !m.homepage.contains('*')), "homepage", "must be an https address");
    m.protocol = r.required<int>(raw.protocol, "protocol");
    r.check(m.protocol >= 1, "protocol", "must be 1 or more");
    read_run(r, raw.run, m);

    m.activation = r.optional<std::vector<std::string>>(raw.activation, "activation");
    for (const std::string& name : r.optional<std::vector<std::string>>(raw.permissions, "permissions")) {
        const auto p = permission_from(name);
        if (!p) {
            r.fail("permissions", std::format("this version of mpvx doesn't know \"{}\"", name));
        } else if (!m.has(*p)) {
            m.permissions.push_back(*p);
        }
    }
    read_schemes(r, raw.schemes, m.id, m.schemes);
    r.check(m.schemes.empty() || m.has(Permission::LibraryProvide), "schemes", "needs the permission \"library.provide\"");
    r.check(!m.schemes.empty() || !m.has(Permission::LibraryProvide), "schemes", "is needed for the permission \"library.provide\"");
    read_hosts(r, raw.stream_hosts, "stream_hosts", m.stream_hosts);
    read_hosts(r, raw.auth_hosts, "auth_hosts", m.auth_hosts);
    m.links = r.optional<std::vector<std::string>>(raw.links, "links");
    r.check(m.links.size() <= kMaxHosts, "links", "has more than 32 entries");
    for (const std::string& link : m.links) {
        const auto star = link.find('*');
        r.check(is_https_url(link, false) && (star == std::string::npos || star == link.size() - 1), "links",
                std::format("\"{}\" must be https://<host>/…, with * only at the end", link));
    }
    read_commands(r, raw.commands, m.commands);
    read_settings(r, raw.settings, m);
    return r.take_errors();
}

[[nodiscard]] std::expected<Manifest, ManifestError> first_error(Manifest m, const std::vector<ManifestError>& errors) {
    std::expected<Manifest, ManifestError> result(std::move(m));
    if (!errors.empty()) result = std::unexpected(errors.front());
    return result;
}

} // namespace

std::expected<Manifest, ManifestError> parse_manifest(std::string_view text) {
    Manifest m;
    const auto errors = read_manifest(text, m);
    return first_error(std::move(m), errors);
}

std::vector<ManifestError> check_package(const std::filesystem::path& folder, Manifest& m) {
    std::vector<ManifestError> errors;
    std::string text;
    if (std::string problem = read_manifest_file(folder / kManifestName, text); !problem.empty()) {
        errors.push_back({"", std::move(problem)});
        return errors;
    }
    errors = read_manifest(text, m);
    if (std::ranges::none_of(errors, [](const ManifestError& e) { return e.field.empty() || e.field.starts_with("run"); })) {
        if (std::string wrong = entry_problem(folder, m); !wrong.empty()) errors.push_back({"run.entry", std::move(wrong)});
    }
    return errors;
}

std::expected<Manifest, ManifestError> load_package(const std::filesystem::path& folder) {
    Manifest m;
    const auto errors = check_package(folder, m);
    return first_error(std::move(m), errors);
}

} // namespace mpvx::plugin
