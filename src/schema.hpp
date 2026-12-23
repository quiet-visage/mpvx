#pragma once

// Reflection-driven field tables, binder and writer (docs/configuration-ui-spec.md §7.3).
// Private header, shared by src/config.cpp and the tests.
//
// A "root" is an aggregate whose members are sections (Config, State); each section is an
// aggregate whose members are fields. Everything here is generated from those declarations
// and their cfg:: annotations; nothing is written twice.

#include "mpvx/config.hpp"
#include "mpvx/platform/caps.hpp"
#include "toml_subset.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <format>
#include <meta>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace mpvx::schema {

namespace meta = std::meta;

// --- Reflection walk ------------------------------------------------------------------------

// Not named members_of: ADL on meta::info would also find std::meta::members_of (clang-p2996).
consteval std::vector<meta::info> data_members_of(meta::info type) {
    return meta::nonstatic_data_members_of(type, meta::access_context::unchecked());
}

// Section members that use the generic field codec.
consteval std::vector<meta::info> sections_of(meta::info root) {
    std::vector<meta::info> out;
    for (meta::info s : data_members_of(root)) {
        if (!has_annotation<cfg::custom>(s)) out.push_back(s);
    }
    return out;
}

// cfg::platforms: does the field exist on the platform this build is for?
consteval bool on_this_platform(meta::info field) {
    const auto p = annotation_of<cfg::platforms>(field);
    if (!p) return true;
    return platform::caps::android ? p->android : p->desktop;
}

consteval std::vector<meta::info> fields_of(meta::info section) {
    std::vector<meta::info> out;
    for (meta::info f : data_members_of(meta::remove_cvref(meta::type_of(section)))) {
        if (on_this_platform(f)) out.push_back(f);
    }
    return out;
}

template <typename Root>
consteval std::size_t field_count() {
    std::size_t n = 0;
    for (meta::info s : sections_of(^^Root)) n += fields_of(s).size();
    return n;
}

constexpr uint64_t kFnvBasis = 14695981039346656037ULL;
constexpr uint64_t fnv1a(uint64_t h, std::string_view s) noexcept {
    for (char ch : s) {
        h ^= static_cast<unsigned char>(ch);
        h *= 1099511628211ULL;
    }
    return h;
}
constexpr uint64_t key_hash(std::string_view section, std::string_view key) noexcept {
    return fnv1a(fnv1a(fnv1a(kFnvBasis, section), "."), key);
}
constexpr uint64_t dotted_hash(std::string_view dotted) noexcept { return fnv1a(kFnvBasis, dotted); }

consteval const char* static_str(std::string_view s) { return std::define_static_string(s); }

consteval SettingKind kind_of(meta::info field) {
    const meta::info t = meta::remove_cvref(meta::type_of(field));
    const std::string name(meta::identifier_of(field));
    if (t == ^^bool) return SettingKind::Toggle;
    if (meta::is_enum_type(t)) {
        return meta::enumerators_of(t).size() <= 5 ? SettingKind::Segmented : SettingKind::Dropdown;
    }
    if (t == ^^cfg::action) return SettingKind::Button;
    if (t == ^^std::filesystem::path) return SettingKind::Folder;
    if (t == meta::dealias(^^std::string)) return SettingKind::Text;
    if (t == ^^std::vector<std::string>) {
        const bool langs = has_annotation<cfg::languages>(field);
        const bool roots = has_annotation<cfg::roots>(field);
        if (langs == roots) throw static_str("vector<string> member needs exactly one of cfg::languages, cfg::roots: " + name);
        return roots ? SettingKind::RootList : SettingKind::LanguageList;
    }
    if (meta::is_arithmetic_type(t)) {
        if (!has_annotation<cfg::range>(field)) throw static_str("number member needs cfg::range: " + name);
        return SettingKind::Slider;
    }
    throw static_str("unsupported config member type: " + name);
}

consteval std::span<const char* const> enum_names(meta::info t) {
    std::vector<const char*> v;
    for (meta::info e : meta::enumerators_of(t)) v.push_back(enumerator_file_name(e));
    return std::define_static_array(v);
}

consteval std::span<const char* const> enum_labels(meta::info t) {
    std::vector<const char*> v;
    for (meta::info e : meta::enumerators_of(t)) {
        auto l = annotation_of<cfg::label>(e);
        v.push_back(l ? l->v : enumerator_file_name(e));
    }
    return std::define_static_array(v);
}

consteval FieldMeta make_meta(meta::info section, meta::info field, FieldId id) {
    const meta::info t = meta::remove_cvref(meta::type_of(field));
    const std::string sec(meta::identifier_of(section));
    const std::string key(meta::identifier_of(field));
    FieldMeta f{};
    f.id = id;
    f.kind = kind_of(field);
    f.category = annotation_of<Category>(section).value_or(Category::General);
    f.key_hash = key_hash(sec, key);
    f.section = static_str(sec);
    f.key = static_str(key);
    auto sl = annotation_of<cfg::label>(section);
    f.section_label = sl ? sl->v : f.section;
    auto l = annotation_of<cfg::label>(field);
    f.label = l ? l->v : f.key;
    auto h = annotation_of<cfg::help>(field);
    f.help = h ? h->v : "";
    auto u = annotation_of<cfg::unit>(field);
    f.unit = u ? u->v : "";
    auto w = annotation_of<cfg::was>(field);
    f.was = w ? w->v : "";
    auto ph = annotation_of<cfg::placeholder>(field);
    f.placeholder = ph ? ph->v : "";
    auto g = annotation_of<cfg::group>(field);
    f.group = g ? g->v : "";
    if (has_annotation<cfg::validate>(field) && t != meta::dealias(^^std::string)) {
        throw static_str("cfg::validate is only supported on std::string members: " + key);
    }
    if (auto r = annotation_of<cfg::range>(field)) {
        f.has_range = true;
        f.min = r->min;
        f.max = r->max;
        f.step = r->step;
        if (r->min > r->max) throw static_str("cfg::range min > max: " + key);
    }
    f.is_integer = meta::is_integral_type(t) && t != ^^bool;
    f.danger = has_annotation<cfg::danger>(field);
    if (meta::is_enum_type(t)) {
        f.choice_names = enum_names(t);
        f.choice_labels = enum_labels(t);
    }
    return f;
}

template <typename Root>
consteval std::array<FieldMeta, field_count<Root>()> build_meta() {
    std::array<FieldMeta, field_count<Root>()> out{};
    FieldId i = 0;
    for (meta::info s : sections_of(^^Root)) {
        for (meta::info f : fields_of(s)) {
            out[i] = make_meta(s, f, i);
            ++i;
        }
    }
    return out;
}

// --- Numbers --------------------------------------------------------------------------------

constexpr int decimals_of(double x) noexcept {
    double p = 1.0;
    for (int d = 0; d < 9; ++d, p *= 10.0) {
        const double scaled = x * p;
        const double r = scaled < 0 ? -static_cast<double>(static_cast<int64_t>(-scaled + 0.5))
                                    : static_cast<double>(static_cast<int64_t>(scaled + 0.5));
        const double diff = scaled - r;
        if (diff < 1e-9 && diff > -1e-9) return d;
    }
    return 9;
}

// Clamp to [min, max] and snap to min + k * step, rounded to the step's decimals so that
// 0.25 + 15 * 0.05 is exactly 1.0. Idempotent: snap(snap(v)) == snap(v).
inline double snap(double v, double min, double max, double step) noexcept {
    v = std::clamp(v, min, max);
    if (step > 0.0) {
        const double k = std::round((v - min) / step);
        v = min + k * step;
        const int d = std::max(decimals_of(step), decimals_of(min));
        const double p = std::pow(10.0, d);
        v = std::round(v * p) / p;
        v = std::clamp(v, min, max);
    }
    return v;
}

// Shortest round-trip text that TOML reads back as a float (never as an integer).
inline void append_float(std::string& out, double v) {
    std::array<char, 64> buf{};
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), v);
    const std::string_view s(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
    out += s;
    if (s.find_first_of(".eE") == std::string_view::npos) out += ".0";
}

inline std::string format_number(double v) { return std::format("{}", v); }

inline std::string format_fixed(double v, int decimals) { return std::format("{:.{}f}", v, decimals); }

// --- Per-field operations -------------------------------------------------------------------

enum class BindStatus : uint8_t { Ok, Adjusted, Invalid };

template <typename Root>
struct Ops {
    BindStatus (*bind)(Root&, const toml_subset::Value&, const toml_subset::Scratch&, std::string& msg);
    void (*write)(const Root&, std::string& out);  // TOML value text
    bool (*is_default)(const Root&);
    FieldValue (*get)(const Root&);
    SetResult (*set)(Root&, const FieldValue&);
    void (*reset)(Root&);
    bool (*valid)(const Root&);
    std::string (*display)(const Root&);
};

template <typename Root>
const Root& defaults() {
    static const Root d{};
    return d;
}

inline std::string expected_choices(std::span<const char* const> names) {
    std::string s = "expected one of ";
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i) s += ", ";
        s += '"';
        s += names[i];
        s += '"';
    }
    return s;
}

// ISO 639-1/-2 code: two or three lowercase ASCII letters.
inline bool normalize_languages(std::vector<std::string>& v, std::string& msg) {
    bool changed = false;
    for (std::string& code : v) {
        for (char& ch : code) {
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch - 'A' + 'a');
                changed = true;
            }
        }
        if (!is_language_code(code)) {
            msg = std::format("\"{}\" is not an ISO 639 language code (e.g. \"jpn\", \"en\")", code);
            return false;
        }
    }
    if (v.size() > 64) {
        msg = "at most 64 languages";
        return false;
    }
    if (changed) msg = "language codes converted to lowercase";
    return true;
}

template <typename T>
inline std::string adjust_message(double in, double out, const FieldMeta& f) {
    if (in < f.min || in > f.max) {
        return std::format("{} is out of range ({}–{}); using {}", format_number(in), format_number(f.min),
                           format_number(f.max), format_number(out));
    }
    return std::format("{} rounded to {} (step {})", format_number(in), format_number(out), format_number(f.step));
}

template <typename Root, meta::info S, meta::info M>
struct FieldCodec {
    using T = typename[:meta::remove_cvref(meta::type_of(M)):];
    static constexpr FieldMeta kMeta = make_meta(S, M, 0);

    static T& ref(Root& r) { return r.[:S:].[:M:]; }
    static const T& ref(const Root& r) { return r.[:S:].[:M:]; }

    static double snap_num(double v) { return snap(v, kMeta.min, kMeta.max, kMeta.step); }

    static constexpr bool kRoots = has_annotation<cfg::roots>(M);

    // vector<string>: language codes or library roots.
    static bool normalize_list(std::vector<std::string>& v, std::string& msg) {
        if constexpr (kRoots) {
            return normalize_library_roots(v, msg);
        } else {
            return normalize_languages(v, msg);
        }
    }

    // std::string (Text): no control characters, then the field's cfg::validate, if any.
    static bool check_text(std::string_view s, std::string& msg) {
        if (has_control_chars(s)) {
            msg = "control characters are not allowed";
            return false;
        }
        if constexpr (has_annotation<cfg::validate>(M)) {
            constexpr cfg::validate v = *annotation_of<cfg::validate>(M);
            return v.fn(s, msg);
        }
        return true;
    }

    static BindStatus store_number(Root& r, double in, std::string& msg) {
        const double out = snap_num(in);
        if constexpr (std::is_integral_v<T>) {
            ref(r) = static_cast<T>(std::llround(out));
        } else {
            ref(r) = static_cast<T>(out);
        }
        if (!(std::abs(out - in) <= 1e-12)) {
            msg = adjust_message<T>(in, out, kMeta);
            return BindStatus::Adjusted;
        }
        return BindStatus::Ok;
    }

    static BindStatus bind(Root& r, const toml_subset::Value& v, const toml_subset::Scratch& sc, std::string& msg) {
        if constexpr (std::is_same_v<T, bool>) {
            if (const bool* b = std::get_if<bool>(&v)) {
                ref(r) = *b;
                return BindStatus::Ok;
            }
            msg = "expected true or false";
            return BindStatus::Invalid;
        } else if constexpr (std::is_enum_v<T>) {
            if (const auto* s = std::get_if<toml_subset::StrRef>(&v)) {
                if (auto e = enum_from_name<T>(sc.str(*s))) {
                    ref(r) = *e;
                    return BindStatus::Ok;
                }
                msg = std::format("unknown value \"{}\"; {}", sc.str(*s), expected_choices(kMeta.choice_names));
                return BindStatus::Invalid;
            }
            msg = expected_choices(kMeta.choice_names);
            return BindStatus::Invalid;
        } else if constexpr (std::is_arithmetic_v<T>) {
            if (const int64_t* i = std::get_if<int64_t>(&v)) return store_number(r, static_cast<double>(*i), msg);
            if constexpr (std::is_floating_point_v<T>) {
                if (const double* d = std::get_if<double>(&v)) return store_number(r, *d, msg);
                msg = "expected a number";
            } else {
                msg = std::get_if<double>(&v) ? "expected a whole number" : "expected an integer";
            }
            return BindStatus::Invalid;
        } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
            if (const auto* l = std::get_if<toml_subset::StrList>(&v)) {
                std::vector<std::string> out;
                out.reserve(l->count);
                for (uint32_t i = 0; i < l->count; ++i) out.emplace_back(sc.item(*l, i));
                if (!normalize_list(out, msg)) return BindStatus::Invalid;
                ref(r) = std::move(out);
                return msg.empty() ? BindStatus::Ok : BindStatus::Adjusted;
            }
            msg = kRoots ? "expected a list of folders, e.g. [\"/home/me/Videos\"]"
                         : "expected a list of strings, e.g. [\"jpn\", \"eng\"]";
            return BindStatus::Invalid;
        } else if constexpr (std::is_same_v<T, std::string>) {
            if (const auto* s = std::get_if<toml_subset::StrRef>(&v)) {
                const std::string_view text = sc.str(*s);
                if (!check_text(text, msg)) return BindStatus::Invalid;
                ref(r) = std::string(text);
                return BindStatus::Ok;
            }
            msg = "expected a string";
            return BindStatus::Invalid;
        } else if constexpr (std::is_same_v<T, std::filesystem::path>) {
            if (const auto* s = std::get_if<toml_subset::StrRef>(&v)) {
                ref(r) = std::filesystem::path(std::string(sc.str(*s)));
                return BindStatus::Ok;
            }
            msg = "expected a path string";
            return BindStatus::Invalid;
        } else {
            static_assert(std::is_same_v<T, cfg::action>);
            msg = "this is a Settings button, not a stored value";
            return BindStatus::Invalid;
        }
    }

    static void write(const Root& r, std::string& out) {
        const T& f = ref(r);
        if constexpr (std::is_same_v<T, bool>) {
            out += f ? "true" : "false";
        } else if constexpr (std::is_enum_v<T>) {
            toml_subset::append_basic_string(out, enum_name(f));
        } else if constexpr (std::is_integral_v<T>) {
            out += std::format("{}", f);
        } else if constexpr (std::is_floating_point_v<T>) {
            append_float(out, static_cast<double>(f));
        } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
            out += '[';
            for (std::size_t i = 0; i < f.size(); ++i) {
                if (i) out += ", ";
                toml_subset::append_basic_string(out, f[i]);
            }
            out += ']';
        } else if constexpr (std::is_same_v<T, std::string>) {
            toml_subset::append_basic_string(out, f);
        } else if constexpr (std::is_same_v<T, std::filesystem::path>) {
            toml_subset::append_basic_string(out, f.string());
        }
    }

    static bool is_default(const Root& r) {
        if constexpr (std::is_same_v<T, float>) {
            return std::abs(ref(r) - ref(defaults<Root>())) <= 1e-6f;
        } else if constexpr (std::is_floating_point_v<T>) {
            return std::abs(ref(r) - ref(defaults<Root>())) <= 1e-12;
        } else {
            return ref(r) == ref(defaults<Root>());
        }
    }

    static FieldValue get(const Root& r) {
        const T& f = ref(r);
        if constexpr (std::is_same_v<T, bool>) {
            return f;
        } else if constexpr (std::is_enum_v<T>) {
            return enum_index(f);
        } else if constexpr (std::is_arithmetic_v<T>) {
            return static_cast<double>(f);
        } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
            return f;
        } else if constexpr (std::is_same_v<T, std::string>) {
            return f;
        } else if constexpr (std::is_same_v<T, std::filesystem::path>) {
            return f.string();
        } else {
            return std::monostate{};
        }
    }

    static SetResult set(Root& r, const FieldValue& v) {
        SetResult res;
        auto set_wrong = [&] {
            res.status = SetStatus::Invalid;
            res.message = "wrong value type";
        };
        if constexpr (std::is_same_v<T, bool>) {
            const bool* b = std::get_if<bool>(&v);
            if (!b) {
                set_wrong();
                return res;
            }
            ref(r) = *b;
        } else if constexpr (std::is_enum_v<T>) {
            const std::size_t* i = std::get_if<std::size_t>(&v);
            if (!i) {
                set_wrong();
                return res;
            }
            auto e = enum_from_index<T>(*i);
            if (!e) {
                res.status = SetStatus::Invalid;
                res.message = "unknown choice";
                return res;
            }
            ref(r) = *e;
        } else if constexpr (std::is_arithmetic_v<T>) {
            const double* d = std::get_if<double>(&v);
            if (!d || !std::isfinite(*d)) {
                set_wrong();
                return res;
            }
            std::string msg;
            if (store_number(r, *d, msg) == BindStatus::Adjusted) {
                res.status = SetStatus::Adjusted;
                res.message = std::move(msg);
            }
        } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
            const auto* l = std::get_if<std::vector<std::string>>(&v);
            if (!l) {
                set_wrong();
                return res;
            }
            std::vector<std::string> out = *l;
            std::string msg;
            if (!normalize_list(out, msg)) {
                res.status = SetStatus::Invalid;
                res.message = std::move(msg);
                return res;
            }
            if (kRoots && !msg.empty()) {
                res.status = SetStatus::Adjusted;
                res.message = std::move(msg);
            }
            ref(r) = std::move(out);
        } else if constexpr (std::is_same_v<T, std::string>) {
            const auto* s = std::get_if<std::string>(&v);
            if (!s) {
                set_wrong();
                return res;
            }
            std::string msg;
            if (!check_text(*s, msg)) {
                res.status = SetStatus::Invalid;
                res.message = std::move(msg);
                return res;
            }
            ref(r) = *s;
        } else if constexpr (std::is_same_v<T, std::filesystem::path>) {
            const auto* s = std::get_if<std::string>(&v);
            if (!s) {
                set_wrong();
                return res;
            }
            ref(r) = std::filesystem::path(*s);
        } else {
            res.status = SetStatus::Invalid;
            res.message = "this is a Settings button, not a stored value";
        }
        return res;
    }

    static void reset(Root& r) { ref(r) = ref(defaults<Root>()); }

    static bool valid(const Root& r) {
        const T& f = ref(r);
        if constexpr (std::is_enum_v<T>) {
            return enum_valid(f);
        } else if constexpr (std::is_same_v<T, bool>) {
            return true;
        } else if constexpr (std::is_arithmetic_v<T>) {
            const auto d = static_cast<double>(f);
            return d >= kMeta.min && d <= kMeta.max && std::abs(snap_num(d) - d) <= 1e-12;
        } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
            if constexpr (kRoots) {
                std::vector<std::string> copy = f;
                std::string msg;
                return normalize_library_roots(copy, msg) && copy == f;
            } else {
                if (f.size() > 64) return false;
                return std::ranges::all_of(f, [](const std::string& c) { return is_language_code(c); });
            }
        } else if constexpr (std::is_same_v<T, std::string>) {
            std::string msg;
            return check_text(f, msg);
        } else {
            return true;
        }
    }

    static std::string display(const Root& r) {
        const T& f = ref(r);
        if constexpr (std::is_same_v<T, bool>) {
            return f ? "On" : "Off";
        } else if constexpr (std::is_enum_v<T>) {
            const std::size_t i = enum_index(f);
            return i < kMeta.choice_labels.size() ? kMeta.choice_labels[i] : "";
        } else if constexpr (std::is_arithmetic_v<T>) {
            const int d = std::is_integral_v<T> ? 0 : std::max(decimals_of(kMeta.step), decimals_of(kMeta.min));
            std::string s = format_fixed(static_cast<double>(f), d);
            const std::string_view unit = kMeta.unit;
            if (!unit.empty()) {
                if (unit != "×" && unit != "%") s += ' ';
                s += unit;
            }
            return s;
        } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
            std::string s;
            for (std::size_t i = 0; i < f.size(); ++i) {
                if (i) s += ", ";
                s += f[i];
            }
            return s;
        } else if constexpr (std::is_same_v<T, std::string>) {
            return f;
        } else if constexpr (std::is_same_v<T, std::filesystem::path>) {
            return f.string();
        } else {
            return "";
        }
    }

    static constexpr Ops<Root> ops() {
        return Ops<Root>{&bind, &write, &is_default, &get, &set, &reset, &valid, &display};
    }
};

template <typename Root>
consteval std::array<Ops<Root>, field_count<Root>()> build_ops() {
    std::array<Ops<Root>, field_count<Root>()> out{};
    std::size_t i = 0;
    template for (constexpr meta::info s : std::define_static_array(sections_of(^^Root))) {
        template for (constexpr meta::info m : std::define_static_array(fields_of(s))) {
            out[i++] = FieldCodec<Root, s, m>::ops();
        }
    }
    return out;
}

struct HashEntry {
    uint64_t hash;
    FieldId id;
};

template <typename Root>
consteval std::array<HashEntry, field_count<Root>()> build_by_hash() {
    constexpr auto metas = build_meta<Root>();
    std::array<HashEntry, field_count<Root>()> out{};
    for (std::size_t i = 0; i < metas.size(); ++i) out[i] = {metas[i].key_hash, metas[i].id};
    std::ranges::sort(out, [](HashEntry a, HashEntry b) { return a.hash < b.hash; });
    for (std::size_t i = 1; i < out.size(); ++i) {
        if (out[i].hash == out[i - 1].hash) throw "FNV-1a hash collision between two config keys";
    }
    return out;
}

template <typename Root>
consteval std::span<const HashEntry> build_aliases() {
    constexpr auto metas = build_meta<Root>();
    std::vector<HashEntry> out;
    for (const FieldMeta& f : metas) {
        if (f.was[0] != '\0') out.push_back({dotted_hash(f.was), f.id});
    }
    std::ranges::sort(out, [](HashEntry a, HashEntry b) { return a.hash < b.hash; });
    return std::define_static_array(out);
}

template <typename Root>
struct Schema {
    static constexpr std::size_t N = field_count<Root>();
    static constexpr std::array<FieldMeta, N> meta = build_meta<Root>();
    static constexpr std::array<Ops<Root>, N> ops = build_ops<Root>();
    static constexpr std::array<HashEntry, N> by_hash = build_by_hash<Root>();
    static constexpr std::span<const HashEntry> aliases = build_aliases<Root>();

    static std::optional<FieldId> find(std::string_view section, std::string_view key) noexcept {
        const uint64_t h = key_hash(section, key);
        auto it = std::ranges::lower_bound(by_hash, h, {}, &HashEntry::hash);
        if (it == by_hash.end() || it->hash != h) return std::nullopt;
        const FieldMeta& f = meta[it->id];
        if (section != f.section || key != f.key) return std::nullopt;
        return it->id;
    }

    static std::optional<FieldId> find_alias(std::string_view section, std::string_view key) noexcept {
        const uint64_t h = key_hash(section, key);
        auto it = std::ranges::lower_bound(aliases, h, {}, &HashEntry::hash);
        if (it == aliases.end() || it->hash != h) return std::nullopt;
        const std::string_view was = meta[it->id].was;
        if (was.size() != section.size() + 1 + key.size() || !was.starts_with(section) ||
            was[section.size()] != '.' || !was.ends_with(key)) {
            return std::nullopt;
        }
        return it->id;
    }

    static bool all_valid(const Root& r) {
        for (const auto& o : ops) {
            if (!o.valid(r)) return false;
        }
        return true;
    }
};

// --- Binder: Entry -> Root -------------------------------------------------------------------

// Keep: like Unknown (written back unchanged), but nothing to report.
enum class CustomResult : uint8_t { NotMine, Handled, Unknown, Keep };

struct NoCustom {
    template <typename Root>
    CustomResult operator()(Root&, const toml_subset::Entry&, const toml_subset::Scratch&,
                            std::vector<ConfigProblem>&) const {
        return CustomResult::NotMine;
    }
};

inline constexpr std::size_t kMaxBinderProblems = 100;

template <typename Root, typename Custom = NoCustom>
struct Binder {
    Root& root;
    const toml_subset::Scratch& scratch;
    std::vector<ConfigProblem>& problems;
    std::vector<PassthroughEntry>& passthrough;
    Custom custom{};
    int64_t schema_version{0};
    bool have_schema{false};
    std::size_t dropped{0};
    std::unordered_map<std::string, std::size_t> passthrough_index{};

    void report(const toml_subset::Entry& e, Severity sev, std::string message) {
        if (problems.size() >= kMaxBinderProblems) {
            ++dropped;
            return;
        }
        problems.push_back({e.pos.line, e.pos.column, dotted(e), std::move(message), sev});
    }

    static std::string dotted(const toml_subset::Entry& e) {
        return e.section.empty() ? std::string(e.key) : std::format("{}.{}", e.section, e.key);
    }

    // Later definitions replace earlier ones in place (first-appearance order is kept).
    void keep_passthrough(const toml_subset::Entry& e) {
        std::string id;
        id.reserve(e.section.size() + 1 + e.key.size());
        id.append(e.section).push_back('\x1f');
        id.append(e.key);
        const auto [it, inserted] = passthrough_index.try_emplace(std::move(id), passthrough.size());
        if (!inserted) {
            passthrough[it->second].raw = std::string(e.raw);
            return;
        }
        passthrough.push_back({std::string(e.section), std::string(e.key), std::string(e.raw)});
    }

    void apply(FieldId id, const toml_subset::Entry& e, std::string_view note) {
        std::string msg;
        const BindStatus st = Schema<Root>::ops[id].bind(root, e.value, scratch, msg);
        if (st == BindStatus::Invalid) {
            report(e, Severity::Error, std::move(msg) + "; default kept");
        } else if (st == BindStatus::Adjusted) {
            report(e, Severity::Warning, std::move(msg));
        }
        if (!note.empty() && st != BindStatus::Invalid) report(e, Severity::Warning, std::string(note));
    }

    void operator()(const toml_subset::Entry& e) {
        if (e.section.empty() && e.key == "schema") {
            if (const int64_t* v = std::get_if<int64_t>(&e.value)) {
                schema_version = *v;
                have_schema = true;
            } else {
                report(e, Severity::Error, "schema must be an integer");
            }
            return;
        }
        switch (custom(root, e, scratch, problems)) {
            case CustomResult::Handled:
                return;
            case CustomResult::Unknown:
                keep_passthrough(e);
                report(e, Severity::Info, "unknown key; kept as is");
                return;
            case CustomResult::Keep:
                keep_passthrough(e);
                return;
            case CustomResult::NotMine:
                break;
        }
        if (auto id = Schema<Root>::find(e.section, e.key)) {
            apply(*id, e, {});
            return;
        }
        if (auto id = Schema<Root>::find_alias(e.section, e.key)) {
            const FieldMeta& f = Schema<Root>::meta[*id];
            apply(*id, e, std::format("renamed to {}.{}; the old name is not written back", f.section, f.key));
            return;
        }
        keep_passthrough(e);
        report(e, Severity::Info, "unknown key; kept as is");
    }

    void finish(std::span<const ConfigProblem>) {
        if (dropped > 0 && !problems.empty()) {
            const ConfigProblem& last = problems.back();
            problems.push_back({last.line, last.column, {}, std::format("{} more problems not shown", dropped), Severity::Info});
        }
    }
};

// Merge syntax and binder problems into one list ordered by position.
inline std::vector<ConfigProblem> merge_problems(std::vector<ConfigProblem> a, std::vector<ConfigProblem> b) {
    a.insert(a.end(), std::make_move_iterator(b.begin()), std::make_move_iterator(b.end()));
    std::ranges::stable_sort(a, [](const ConfigProblem& x, const ConfigProblem& y) {
        return x.line != y.line ? x.line < y.line : x.column < y.column;
    });
    return a;
}

// --- Writer: Root -> TOML ---------------------------------------------------------------------

inline constexpr std::size_t kMaxPassthroughBytes = 128 * 1024;

struct NoCustomWriter {
    template <typename Root>
    void operator()(const Root&, std::string_view, std::string&) const {}
};

// Sparse writer: emits a member only if it differs from its default; sections with nothing to
// emit are skipped. Unknown keys from `passthrough` are written back in their sections.
template <typename Root, typename CustomWriter = NoCustomWriter>
void write_sections(const Root& r, std::span<const PassthroughEntry> passthrough, std::string& out,
                    CustomWriter custom = {}) {
    std::string tables;
    std::vector<std::string_view> emitted;
    std::size_t pt_budget = kMaxPassthroughBytes;

    auto append_passthrough = [&](std::string& lines, std::string_view section) {
        for (const PassthroughEntry& p : passthrough) {
            if (p.section != section) continue;
            const std::size_t cost = p.key.size() + p.raw.size() + 4;
            if (cost > pt_budget) continue;
            pt_budget -= cost;
            lines += std::format("{} = {}\n", p.key, p.raw);
        }
    };

    template for (constexpr meta::info s : std::define_static_array(data_members_of(^^Root))) {
        constexpr std::string_view name = meta::identifier_of(s);
        std::string lines;
        if constexpr (has_annotation<cfg::custom>(s)) {
            custom(r, name, lines);
        } else {
            template for (constexpr meta::info m : std::define_static_array(fields_of(s))) {
                using Codec = FieldCodec<Root, s, m>;
                if (!Codec::is_default(r)) {
                    lines += meta::identifier_of(m);
                    lines += " = ";
                    Codec::write(r, lines);
                    lines += '\n';
                }
            }
        }
        append_passthrough(lines, name);
        if (!lines.empty()) {
            tables += std::format("\n[{}]\n", name);
            tables += lines;
            emitted.push_back(name);
        }
    }

    // Unknown tables, in order of first appearance.
    std::vector<std::string_view> unknown;
    for (const PassthroughEntry& p : passthrough) {
        if (p.section.empty() || p.section == "schema") continue;
        bool known = false;
        template for (constexpr meta::info s : std::define_static_array(data_members_of(^^Root))) {
            if (p.section == meta::identifier_of(s)) known = true;
        }
        if (known || std::ranges::find(unknown, std::string_view(p.section)) != unknown.end()) continue;
        unknown.push_back(p.section);
    }
    for (std::string_view sec : unknown) {
        std::string lines;
        append_passthrough(lines, sec);
        if (lines.empty()) continue;
        tables += std::format("\n[{}]\n", sec);
        tables += lines;
        emitted.push_back(sec);
    }

    // Unknown root keys come before any table; skip ones that would collide with a table.
    for (const PassthroughEntry& p : passthrough) {
        if (!p.section.empty() || p.key == "schema") continue;
        if (std::ranges::find(emitted, std::string_view(p.key)) != emitted.end()) continue;
        const std::size_t cost = p.key.size() + p.raw.size() + 4;
        if (cost > pt_budget) continue;
        pt_budget -= cost;
        out += std::format("{} = {}\n", p.key, p.raw);
    }
    out += tables;
}

} // namespace mpvx::schema
