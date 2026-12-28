#include "mpvx/config.hpp"

#include "mpvx/remote_uri.hpp"
#include "schema.hpp"
#include "toml_subset.hpp"

#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <format>
#include <fstream>
#include <system_error>
#include <utility>

namespace mpvx {

namespace {

using ConfigSchema = schema::Schema<Config>;
using StateSchema = schema::Schema<State>;

constexpr std::string_view kConfigHeader =
    "# mpvx configuration. Written by mpvx; only values that differ from the defaults are stored.\n"
    "# You can edit this file while mpvx is closed, or use Settings › About › Reload from disk.\n"
    "# Comments you add are not preserved when mpvx saves.\n";

constexpr std::string_view kStateHeader =
    "# mpvx remembered state (volume, sidebar, window). Written by mpvx on exit.\n";

std::optional<std::string> read_file_limited(const std::filesystem::path& path, std::size_t limit,
                                             std::string& error, bool& exists) {
    std::error_code ec;
    exists = std::filesystem::exists(path, ec);
    if (!exists) return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = std::strerror(errno);
        return std::nullopt;
    }
    std::string data;
    data.resize(limit + 1);
    in.read(data.data(), static_cast<std::streamsize>(data.size()));
    data.resize(static_cast<std::size_t>(in.gcount()));
    return data;
}

std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

// Local root in canonical spelling: lexically normal, no trailing slash (except "/").
std::string normalize_local_root(std::string_view s) {
    std::string out = std::filesystem::path(std::string(s)).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

// Folder picked on Android (docs/android-port-spec.md §6.2): content://<authority>/tree/<id>.
bool is_content_uri(std::string_view s) noexcept {
    constexpr std::string_view scheme = "content://";
    return s.size() > scheme.size() && s.starts_with(scheme);
}

// Roots that are opaque URIs, not paths: compared and stored verbatim.
bool is_uri_root(std::string_view s) noexcept { return is_remote_uri(s) || is_content_uri(s) || is_unclaimed_remote_uri(s); }

// True if `inner` is `outer` or lies under it.
bool root_within(std::string_view inner, std::string_view outer) noexcept {
    if (is_uri_root(inner) || is_uri_root(outer)) return inner == outer;
    if (inner == outer) return true;
    if (outer == "/") return inner.starts_with('/');
    return inner.size() > outer.size() && inner.starts_with(outer) && inner[outer.size()] == '/';
}

constexpr std::string_view kPluginTable = "plugin-";
constexpr std::string_view kPluginEnabled = "enabled";
constexpr std::string_view kCloudTable = "cloud";  // of mpvx's own Google Drive, before it became a plugin

// Custom codec for config.toml (§7.2). Claims [keybinds] and the legacy library.root key.
//
// [keybinds]: absent key = default bindings; [] = explicitly unbound; at most two chords. When
// the file gives one chord to two actions in overlapping contexts, the later entry wins and the
// earlier action loses that chord.
//
// library.root (docs/google-drive-spec.md §6.1): the single folder became the `roots` list. If
// the legacy key is present and `roots` is absent, roots = [root]. cfg::was cannot express this
// because the type changes, and because the rule depends on `roots` being absent.
//
// [plugin-<id>] (docs/plugin-system-spec.md §10.3): stays with the unknown tables, because only
// the plugin's manifest says which keys exist, and the plugin may not be installed.
struct ConfigCodec {
    struct Explicit {
        Action action;
        Bindings chords;
        toml_subset::Pos pos;
    };
    std::vector<Explicit> entries;  // file order

    static void report(std::vector<ConfigProblem>& problems, toml_subset::Pos pos, std::string_view key,
                       Severity sev, std::string message) {
        if (problems.size() >= schema::kMaxBinderProblems) return;
        problems.push_back({pos.line, pos.column, std::format("keybinds.{}", key), std::move(message), sev});
    }

    std::optional<std::string> legacy_root;
    toml_subset::Pos legacy_pos{};
    bool roots_seen{false};

    schema::CustomResult operator()(Config&, const toml_subset::Entry& e, const toml_subset::Scratch& sc,
                                    std::vector<ConfigProblem>& problems) {
        if (e.section == "library") {
            if (e.key == "roots") {
                roots_seen = true;
                return schema::CustomResult::NotMine;
            }
            if (e.key != "root") return schema::CustomResult::NotMine;
            if (const auto* s = std::get_if<toml_subset::StrRef>(&e.value)) {
                legacy_root = std::string(sc.str(*s));
                legacy_pos = e.pos;
            } else if (problems.size() < schema::kMaxBinderProblems) {
                problems.push_back({e.pos.line, e.pos.column, "library.root", "expected a path string; ignored",
                                    Severity::Error});
            }
            return schema::CustomResult::Handled;
        }
        if (e.section.starts_with(kPluginTable)) {
            if (e.key != kPluginEnabled || std::holds_alternative<bool>(e.value)) return schema::CustomResult::Keep;
            if (problems.size() < schema::kMaxBinderProblems) {
                problems.push_back({e.pos.line, e.pos.column, std::format("{}.{}", e.section, e.key),
                                    "expected true or false; default kept", Severity::Error});
            }
            return schema::CustomResult::Handled;
        }
        if (e.section == kCloudTable) return schema::CustomResult::Keep;
        if (e.section != "keybinds") return schema::CustomResult::NotMine;
        const auto action = action_from_key(e.key);
        // Of a plugin's command: only checked here, because the plugin may not be installed.
        const bool of_plugin = e.key.starts_with(kPluginTable) && e.key.contains('_');
        if (!action && !of_plugin) return schema::CustomResult::Unknown;
        const auto* list = std::get_if<toml_subset::StrList>(&e.value);
        if (!list) {
            report(problems, e.pos, e.key, Severity::Error,
                   "expected a list of shortcuts, e.g. [\"Ctrl+B\"]; default kept");
            return schema::CustomResult::Handled;
        }
        Bindings chords;
        bool warned_extra = false;
        for (uint32_t i = 0; i < list->count; ++i) {
            const std::string_view text = sc.item(*list, i);
            const auto c = parse_chord(text);
            if (!c) {
                report(problems, e.pos, e.key, Severity::Error,
                       std::format("\"{}\": {}; ignored", text, chord_error_message(c.error())));
                continue;
            }
            if (std::ranges::find(chords, *c) != chords.end()) {
                report(problems, e.pos, e.key, Severity::Warning, std::format("\"{}\" is listed twice", text));
                continue;
            }
            if (chords.size() == kMaxBindings) {
                if (!warned_extra) {
                    report(problems, e.pos, e.key, Severity::Warning,
                           std::format("at most {} shortcuts per action; the rest are ignored", kMaxBindings));
                    warned_extra = true;
                }
                continue;
            }
            chords.push_back(*c);
        }
        if (of_plugin) return schema::CustomResult::Keep;
        std::erase_if(entries, [&](const Explicit& x) { return x.action == *action; });
        entries.push_back({*action, chords, e.pos});
        return schema::CustomResult::Handled;
    }

    // Reported as Info, not Warning: a migration is not a problem with the file, so it must not
    // trigger the startup toast or keep a config.toml.bak.
    void finish_library(LibraryConfig& lib, std::vector<ConfigProblem>& problems) const {
        if (!legacy_root) return;
        auto note = [&](std::string message) {
            if (problems.size() < schema::kMaxBinderProblems) {
                problems.push_back({legacy_pos.line, legacy_pos.column, "library.root", std::move(message), Severity::Info});
            }
        };
        if (roots_seen) {
            note("library.root is ignored because library.roots is set; the old key is not written back");
            return;
        }
        std::vector<std::string> roots;
        if (!trim(*legacy_root).empty()) roots.push_back(*legacy_root);
        std::string msg;
        (void)normalize_library_roots(roots, msg);
        lib.roots = std::move(roots);
        note(msg.empty() ? std::string("moved library.root to library.roots")
                         : std::format("moved library.root to library.roots; {}", msg));
    }

    void finish(Keymap& out, std::vector<ConfigProblem>& problems) {
        Keymap k = Keymap::defaults();
        std::array<bool, kActionCount> is_explicit{};
        for (std::size_t i = 0; i < entries.size(); ++i) {
            Explicit& cur = entries[i];
            const ActionMeta& cm = action_meta(cur.action);
            for (KeyChord c : cur.chords) {
                for (std::size_t j = 0; j < i; ++j) {
                    Explicit& prev = entries[j];
                    const ActionMeta& pm = action_meta(prev.action);
                    if (!contexts_overlap(pm.ctx, cm.ctx)) continue;
                    if (erase(prev.chords, c) > 0) { // std:: or compat::erase via ADL
                        report(problems, cur.pos, cm.key, Severity::Warning,
                               std::format("{} is also bound to \"{}\" ({}); the later entry wins", format_chord(c),
                                           pm.label, pm.ctx_label));
                    }
                }
            }
            is_explicit[std::to_underlying(cur.action)] = true;
        }
        for (const Explicit& x : entries) k[x.action] = x.chords;
        // Actions left at their defaults lose a chord the file gave to another action.
        for (const ActionMeta& m : kActions) {
            if (is_explicit[std::to_underlying(m.action)]) continue;
            Bindings& b = k[m.action];
            for (const Explicit& x : entries) {
                const ActionMeta& xm = action_meta(x.action);
                if (!contexts_overlap(xm.ctx, m.ctx)) continue;
                for (KeyChord c : x.chords) {
                    if (erase(b, c) > 0) { // std:: or compat::erase via ADL
                        report(problems, x.pos, xm.key, Severity::Info,
                               std::format("{} now belongs to \"{}\"; removed from \"{}\"", format_chord(c), xm.label,
                                           m.label));
                    }
                }
            }
        }
        out = k;
    }
};

// ["Ctrl+B", "F2"]
std::string chord_list(const Bindings& b) {
    std::string out = "[";
    for (std::size_t i = 0; i < b.size(); ++i) {
        if (i) out += ", ";
        toml_subset::append_basic_string(out, format_chord(b[i]));
    }
    return out + "]";
}

// Gives `fn` the value that a kept entry's source text stands for.
template <typename Fn>
void read_raw(std::string_view raw, Fn&& fn) {
    toml_subset::Scratch scratch;
    std::vector<ConfigProblem> ignored;
    const std::string line = std::format("v = {}\n", raw);
    toml_subset::parse(line, scratch, [&](const toml_subset::Entry& e) { fn(e.value, scratch); }, ignored);
}

struct KeybindsWriter {
    void operator()(const Config& c, std::string_view section, std::string& lines) const {
        if (section != "keybinds") return;
        const Keymap& defaults = Keymap::defaults();
        for (const ActionMeta& m : kActions) {
            const Bindings& b = c.keybinds[m.action];
            if (b == defaults[m.action]) continue;
            lines += std::format("{} = {}\n", m.key, chord_list(b));
        }
    }
};

} // namespace

// --- Field API ---------------------------------------------------------------------------------

std::span<const FieldMeta> config_fields() noexcept { return ConfigSchema::meta; }

std::optional<FieldId> find_config_field(std::string_view section, std::string_view key) noexcept {
    return ConfigSchema::find(section, key);
}

FieldValue get_field(const Config& c, FieldId id) { return ConfigSchema::ops[id].get(c); }
SetResult set_field(Config& c, FieldId id, const FieldValue& v) { return ConfigSchema::ops[id].set(c, v); }
bool field_is_default(const Config& c, FieldId id) { return ConfigSchema::ops[id].is_default(c); }
void reset_field(Config& c, FieldId id) { ConfigSchema::ops[id].reset(c); }
std::string format_field_value(const Config& c, FieldId id) { return ConfigSchema::ops[id].display(c); }
const Config& default_config() { return schema::defaults<Config>(); }
bool all_fields_valid(const Config& c) { return ConfigSchema::all_valid(c) && keymap_valid(c.keybinds); }

bool keymap_valid(const Keymap& k) {
    for (const Bindings& b : k.bindings) {
        for (KeyChord c : b) {
            const auto back = parse_chord(format_chord(c));
            if (!c.valid() || !back || *back != c) return false;
        }
    }
    return keymap_conflict_free(k);
}

bool is_language_code(std::string_view s) noexcept {
    if (s.size() < 2 || s.size() > 3) return false;
    return std::ranges::all_of(s, [](char ch) { return ch >= 'a' && ch <= 'z'; });
}

bool has_control_chars(std::string_view s) noexcept {
    return std::ranges::any_of(s, [](char ch) {
        const auto c = static_cast<unsigned char>(ch);
        return c < 0x20 || c == 0x7f;
    });
}

bool is_valid_library_root(std::string_view uri) noexcept {
    if (uri.empty() || has_control_chars(uri)) return false;
    if (is_remote_uri(uri)) return scheme_table().is_library_root(uri);
    // A folder of a plugin mpvx doesn't know (any more) stays in the config, so that installing
    // the plugin again brings it back.
    return uri.front() == '/' || is_content_uri(uri) || is_unclaimed_remote_uri(uri);
}

std::optional<std::string> library_root_container(std::span<const std::string> roots, std::string_view candidate) {
    const std::string norm = is_uri_root(candidate) ? std::string(candidate) : normalize_local_root(candidate);
    for (const std::string& r : roots) {
        if (root_within(norm, r)) return r;
    }
    return std::nullopt;
}

bool normalize_library_roots(std::vector<std::string>& roots, std::string& msg) {
    std::vector<std::string> notes;
    std::vector<std::string> clean;
    clean.reserve(roots.size());
    for (const std::string& raw : roots) {
        const std::string_view t = trim(raw);
        if (t.empty()) {
            notes.emplace_back("empty entry removed");
            continue;
        }
        if (!is_valid_library_root(t)) {
            notes.push_back(std::format("\"{}\" is not an absolute folder path or the address of a remote folder; ignored", t));
            continue;
        }
        // Spelling-only changes (whitespace, trailing slash, "a/../b") are silent.
        clean.push_back(is_uri_root(t) ? std::string(t) : normalize_local_root(t));
    }
    // Drop duplicates and roots nested inside another root (whichever order they appear in).
    std::vector<std::string> out;
    out.reserve(clean.size());
    for (std::size_t i = 0; i < clean.size(); ++i) {
        std::optional<std::string> parent;
        for (std::size_t j = 0; j < clean.size() && !parent; ++j) {
            if (i == j) continue;
            const bool dup = clean[i] == clean[j];
            if ((dup && j < i) || (!dup && root_within(clean[i], clean[j]))) parent = clean[j];
        }
        if (parent) {
            notes.push_back(clean[i] == *parent ? std::format("\"{}\" is listed twice", clean[i])
                                                : std::format("\"{}\" is already included in \"{}\"", clean[i], *parent));
            continue;
        }
        out.push_back(clean[i]);  // copy: later entries still compare against clean[i]
    }
    if (out.size() > kMaxLibraryRoots) {
        out.resize(kMaxLibraryRoots);
        notes.push_back(std::format("at most {} library folders; the rest are ignored", kMaxLibraryRoots));
    }
    for (std::size_t i = 0; i < notes.size(); ++i) {
        if (i) msg += "; ";
        msg += notes[i];
    }
    roots = std::move(out);
    return true;
}

bool has_errors_or_warnings(std::span<const ConfigProblem> problems) noexcept {
    return count_errors_or_warnings(problems) > 0;
}

std::size_t count_errors_or_warnings(std::span<const ConfigProblem> problems) noexcept {
    return static_cast<std::size_t>(std::ranges::count_if(
        problems, [](const ConfigProblem& p) { return p.severity != Severity::Info; }));
}

// --- Config file -------------------------------------------------------------------------------

LoadResult parse_config(std::string_view content) noexcept {
    LoadResult r;
    toml_subset::Scratch scratch;
    std::vector<ConfigProblem> syntax;
    std::vector<ConfigProblem> semantic;
    schema::Binder<Config, ConfigCodec> binder{r.config, scratch, semantic, r.passthrough};
    toml_subset::parse(content, scratch, binder, syntax);
    binder.custom.finish(r.config.keybinds, semantic);
    binder.custom.finish_library(r.config.library, semantic);
    binder.finish(syntax);
    r.problems = schema::merge_problems(std::move(syntax), std::move(semantic));
    if (binder.have_schema && binder.schema_version > kConfigSchemaVersion) {
        r.mode = {true, std::format("written by a newer mpvx (schema {})", binder.schema_version)};
        r.problems.insert(r.problems.begin(),
                          ConfigProblem{1, 1, "schema",
                                        "written by a newer version of mpvx; changes are not saved", Severity::Warning});
    }
    return r;
}

LoadResult load_config(const std::filesystem::path& path) noexcept {
    std::string error;
    bool exists = false;
    const auto data = read_file_limited(path, toml_subset::Limits{}.max_input_bytes, error, exists);
    LoadResult r;
    if (data) {
        r = parse_config(*data);
        r.file_existed = true;
        if (has_errors_or_warnings(r.problems)) r.original = *data;
    } else if (exists) {
        r.file_existed = true;
        r.problems.push_back({1, 1, {}, "cannot read the file: " + error, Severity::Error});
        r.mode = {true, path.filename().string() + " could not be read"};
        return r;
    }
    if (!r.mode.read_only) {
        if (std::string reason = unwritable_reason(path); !reason.empty()) r.mode = {true, std::move(reason)};
    }
    return r;
}

std::string serialize_config(const Config& c, std::span<const PassthroughEntry> passthrough) {
    std::string out(kConfigHeader);
    out += std::format("schema = {}\n", kConfigSchemaVersion);
    schema::write_sections(c, passthrough, out, KeybindsWriter{});
    return out;
}

// --- State file --------------------------------------------------------------------------------

StateLoadResult parse_state(std::string_view content) noexcept {
    StateLoadResult r;
    toml_subset::Scratch scratch;
    std::vector<ConfigProblem> syntax;
    std::vector<ConfigProblem> semantic;
    std::vector<PassthroughEntry> ignored;
    schema::Binder<State> binder{r.state, scratch, semantic, ignored};
    toml_subset::parse(content, scratch, binder, syntax);
    r.problems = schema::merge_problems(std::move(syntax), std::move(semantic));
    return r;
}

StateLoadResult load_state(const std::filesystem::path& path) noexcept {
    std::string error;
    bool exists = false;
    const auto data = read_file_limited(path, toml_subset::Limits{}.max_input_bytes, error, exists);
    if (!data) return {};
    return parse_state(*data);
}

std::string serialize_state(const State& s) {
    std::string out(kStateHeader);
    out += std::format("schema = {}\n", kConfigSchemaVersion);
    schema::write_sections(s, {}, out);
    return out;
}

std::string unwritable_reason(const std::filesystem::path& file) {
    std::error_code ec;
    std::filesystem::path target = file;
    if (std::filesystem::is_symlink(file, ec)) {
        auto resolved = std::filesystem::weakly_canonical(file, ec);
        if (!ec) target = resolved;
    }
    std::filesystem::path dir = target.parent_path();
    while (!dir.empty() && !std::filesystem::exists(dir, ec)) {
        const auto parent = dir.parent_path();
        if (parent == dir) break;
        dir = parent;
    }
    if (dir.empty()) dir = ".";
    if (::access(dir.c_str(), W_OK) != 0) {
        return std::format("{} is not writable ({})", dir.string(), std::strerror(errno));
    }
    return {};
}

// --- ConfigStore -----------------------------------------------------------------------------

ConfigStore::ConfigStore(LoadResult loaded, std::filesystem::path path)
    : config_(std::move(loaded.config))
    , path_(std::move(path))
    , passthrough_(std::move(loaded.passthrough))
    , problems_(std::move(loaded.problems))
    , mode_(std::move(loaded.mode)) {
    if (!loaded.original.empty()) backup_ = std::move(loaded.original);
}

SetResult ConfigStore::set(FieldId id, const FieldValue& value) {
    SetResult res;
    if (id >= config_fields().size()) {
        res = {SetStatus::Invalid, "unknown setting"};
        return res;
    }
    Config next = config_;
    res = set_field(next, id, value);
    if (res.status == SetStatus::Invalid) return res;
    const bool changed = !(next == config_);
    config_ = std::move(next);
    if (changed) {
        if (on_changed) on_changed(id);
        mark_dirty();
    }
    return res;
}

void ConfigStore::reset(FieldId id) {
    if (id >= config_fields().size() || field_is_default(config_, id)) return;
    reset_field(config_, id);
    if (on_changed) on_changed(id);
    mark_dirty();
}

void ConfigStore::reset_all() { replace(default_config()); }

void ConfigStore::set_keymap(Keymap keymap) {
    if (keymap == config_.keybinds) return;
    config_.keybinds = keymap;
    if (on_keymap_changed) on_keymap_changed();
    mark_dirty();
}

std::map<std::string, bool> ConfigStore::plugin_switches() const {
    std::map<std::string, bool> out;
    for (const PassthroughEntry& e : passthrough_) {
        if (!e.section.starts_with(kPluginTable) || e.key != kPluginEnabled) continue;
        out[e.section.substr(kPluginTable.size())] = e.raw == "true";
    }
    return out;
}

void ConfigStore::set_plugin_enabled(std::string_view id, bool on) {
    set_raw(std::format("{}{}", kPluginTable, id), kPluginEnabled, on ? "true" : "false");
}

std::map<std::string, ConfigStore::PluginValues> ConfigStore::plugin_values() const {
    std::map<std::string, PluginValues> out;
    for (const PassthroughEntry& e : passthrough_) {
        if (!e.section.starts_with(kPluginTable) || e.key == kPluginEnabled) continue;
        read_raw(e.raw, [&](const toml_subset::Value& v, const toml_subset::Scratch& sc) {
            std::optional<PluginValue> value;
            if (const auto* b = std::get_if<bool>(&v)) value = *b;
            if (const auto* i = std::get_if<int64_t>(&v)) value = static_cast<double>(*i);
            if (const auto* d = std::get_if<double>(&v)) value = *d;
            if (const auto* t = std::get_if<toml_subset::StrRef>(&v)) value = std::string(sc.str(*t));
            if (value) out[e.section.substr(kPluginTable.size())].insert_or_assign(e.key, std::move(*value));
        });
    }
    return out;
}

void ConfigStore::set_plugin_value(std::string_view id, std::string_view key, const std::optional<PluginValue>& value) {
    std::optional<std::string> raw;
    if (value) {
        raw.emplace();
        if (const auto* b = std::get_if<bool>(&*value)) *raw = *b ? "true" : "false";
        if (const auto* d = std::get_if<double>(&*value)) *raw = std::format("{}", *d);
        if (const auto* t = std::get_if<std::string>(&*value)) toml_subset::append_basic_string(*raw, *t);
    }
    set_raw(std::format("{}{}", kPluginTable, id), key, std::move(raw));
}

void ConfigStore::take_over_cloud_settings(bool in_use) {
    constexpr std::string_view kDone = "copied_to_plugin";
    constexpr std::string_view kDrive = "plugin-gdrive";
    const auto raw = [&](std::string_view section, std::string_view key) {
        std::optional<std::string> out;
        const auto it = std::ranges::find_if(passthrough_, [&](const PassthroughEntry& e) { return e.section == section && e.key == key; });
        if (it != passthrough_.end()) out = it->raw;
        return out;
    };
    if (!in_use && !std::ranges::contains(passthrough_, kCloudTable, &PassthroughEntry::section)) return;
    if (raw(kCloudTable, kDone)) return;
    for (const std::string_view key : {"save_format", "save_container", "save_subtitles", "max_active_transfers", "resume_transfers_on_start",
                                       "staging_dir", "ytdlp_path", "frame_thumbnails"}) {
        if (auto value = raw(kCloudTable, key); value && !raw(kDrive, key)) set_raw(kDrive, key, std::move(value));
    }
    // It used mpvx's own setting for them, which a plugin can't see.
    if (!config_.subtitles.languages.empty() && !raw(kDrive, "subtitle_languages")) {
        std::string all;
        for (const std::string& language : config_.subtitles.languages) all += (all.empty() ? "" : ", ") + language;
        set_plugin_value("gdrive", "subtitle_languages", std::move(all));
    }
    // Any plugin can use this one, but it has to ask for each site.
    if (const auto browser = raw(kCloudTable, "cookies_from_browser"); browser && config_.browser_sign_in.browser == SignInBrowser::None) {
        read_raw(*browser, [&](const toml_subset::Value& v, const toml_subset::Scratch& sc) {
            const auto* const name = std::get_if<toml_subset::StrRef>(&v);
            if (const auto known = name ? enum_from_name<SignInBrowser>(sc.str(*name)) : std::nullopt) config_.browser_sign_in.browser = *known;
        });
    }
    // Otherwise a browser that the user turns off later would be back at the next start.
    set_raw(kCloudTable, kDone, "true");
}

std::optional<Bindings> ConfigStore::plugin_keybind(std::string_view key) const {
    const auto it = std::ranges::find_if(passthrough_, [&](const PassthroughEntry& e) { return e.section == "keybinds" && e.key == key; });
    std::optional<Bindings> out;
    if (it == passthrough_.end()) return out;
    read_raw(it->raw, [&](const toml_subset::Value& v, const toml_subset::Scratch& sc) {
        const auto* const list = std::get_if<toml_subset::StrList>(&v);
        if (!list) return;
        out.emplace();
        for (uint32_t i = 0; i < list->count && out->size() < kMaxBindings; ++i) {
            const auto chord = parse_chord(sc.item(*list, i));
            if (chord && std::ranges::find(*out, *chord) == out->end()) out->push_back(*chord);
        }
    });
    return out;
}

void ConfigStore::set_plugin_keybind(std::string_view key, const std::optional<Bindings>& chords) {
    if (chords == plugin_keybind(key)) return;
    set_raw("keybinds", key, chords ? std::optional(chord_list(*chords)) : std::nullopt);
    if (on_keymap_changed) on_keymap_changed();
}

void ConfigStore::set_raw(std::string_view section, std::string_view key, std::optional<std::string> raw) {
    const auto it = std::ranges::find_if(passthrough_, [&](const PassthroughEntry& e) { return e.section == section && e.key == key; });
    if (it == passthrough_.end()) {
        if (!raw) return;
        passthrough_.push_back({std::string(section), std::string(key), std::move(*raw)});
    } else if (!raw) {
        passthrough_.erase(it);
    } else if (it->raw != *raw) {
        it->raw = std::move(*raw);
    } else {
        return;
    }
    mark_dirty();
}

void ConfigStore::replace(Config next) {
    if (next == config_) return;
    const Config prev = std::move(config_);
    config_ = std::move(next);
    if (on_changed) {
        for (const FieldMeta& f : config_fields()) {
            if (get_field(prev, f.id) != get_field(config_, f.id)) on_changed(f.id);
        }
    }
    if (prev.keybinds != config_.keybinds && on_keymap_changed) on_keymap_changed();
    if (on_replaced) on_replaced();
    mark_dirty();
}

void ConfigStore::reload(LoadResult loaded) {
    const Config prev = config_;
    config_ = std::move(loaded.config);
    passthrough_ = std::move(loaded.passthrough);
    problems_ = std::move(loaded.problems);
    mode_ = std::move(loaded.mode);
    backup_.reset();
    if (!loaded.original.empty()) backup_ = std::move(loaded.original);
    dirty_ = false;  // the disk version wins; nothing to save
    if (on_changed) {
        for (const FieldMeta& f : config_fields()) {
            if (get_field(prev, f.id) != get_field(config_, f.id)) on_changed(f.id);
        }
    }
    if (on_keymap_changed) on_keymap_changed();  // the shortcuts of plugins aren't in `keybinds`
    if (on_replaced) on_replaced();
}


std::string ConfigStore::take_serialized() {
    dirty_ = false;
    return serialize_config(config_, passthrough_);
}

std::optional<std::string> ConfigStore::take_backup() { return std::exchange(backup_, std::nullopt); }

void ConfigStore::mark_dirty() {
    dirty_ = true;
    if (on_dirty) on_dirty();
}

} // namespace mpvx
