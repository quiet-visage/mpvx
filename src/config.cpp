#include "mpvx/config.hpp"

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

// [keybinds] codec (§7.2): absent key = default bindings; [] = explicitly unbound; at most
// two chords. When the file gives one chord to two actions in overlapping contexts, the later
// entry wins and the earlier action loses that chord.
struct KeybindsCodec {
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

    schema::CustomResult operator()(Config&, const toml_subset::Entry& e, const toml_subset::Scratch& sc,
                                    std::vector<ConfigProblem>& problems) {
        if (e.section != "keybinds") return schema::CustomResult::NotMine;
        const auto action = action_from_key(e.key);
        if (!action) return schema::CustomResult::Unknown;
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
        std::erase_if(entries, [&](const Explicit& x) { return x.action == *action; });
        entries.push_back({*action, chords, e.pos});
        return schema::CustomResult::Handled;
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
                    if (std::erase(prev.chords, c) > 0) {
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
                    if (std::erase(b, c) > 0) {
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

struct KeybindsWriter {
    void operator()(const Config& c, std::string_view section, std::string& lines) const {
        if (section != "keybinds") return;
        const Keymap& defaults = Keymap::defaults();
        for (const ActionMeta& m : kActions) {
            const Bindings& b = c.keybinds[m.action];
            if (b == defaults[m.action]) continue;
            lines += m.key;
            lines += " = [";
            for (std::size_t i = 0; i < b.size(); ++i) {
                if (i) lines += ", ";
                toml_subset::append_basic_string(lines, format_chord(b[i]));
            }
            lines += "]\n";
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
    schema::Binder<Config, KeybindsCodec> binder{r.config, scratch, semantic, r.passthrough};
    toml_subset::parse(content, scratch, binder, syntax);
    binder.custom.finish(r.config.keybinds, semantic);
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
    if (id >= config_fields().size()) return {SetStatus::Invalid, "unknown setting"};
    Config next = config_;
    SetResult res = set_field(next, id, value);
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
    if (prev.keybinds != config_.keybinds && on_keymap_changed) on_keymap_changed();
    if (on_replaced) on_replaced();
}

void ConfigStore::set_read_only(std::string reason) { mode_ = {true, std::move(reason)}; }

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
