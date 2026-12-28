#include "support/slint_testing.hpp"
#include "app/config_bridge.hpp"
#include "fs_util.hpp"
#include "mpvx/config.hpp"
#include "mpvx/platform/caps.hpp"
#include "schema.hpp"
#include "toml_subset.hpp"
#include "support/test_util.hpp"

#include <private/slint_testing_internal.h>

#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <ranges>
#include <string>
#include <variant>

namespace {

namespace ts = mpvx::toml_subset;

using mpvx::test::read_text;
using mpvx::test::TempDir;

void write_all(const std::filesystem::path& p, std::string_view data) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
}

mpvx::FieldId field(std::string_view section, std::string_view key) {
    auto id = mpvx::find_config_field(section, key);
    REQUIRE(id.has_value());
    return *id;
}

// Raw parse: section.key -> rendered value, plus problems.
struct Raw {
    std::map<std::string, std::string> values;
    std::vector<mpvx::ConfigProblem> problems;
};

Raw parse_raw(std::string_view in) {
    Raw r;
    ts::Scratch sc;
    ts::parse(
        in, sc,
        [&](const ts::Entry& e) {
            std::string v = std::visit(
                [&](const auto& x) -> std::string {
                    using X = std::decay_t<decltype(x)>;
                    if constexpr (std::is_same_v<X, bool>) return x ? "true" : "false";
                    else if constexpr (std::is_same_v<X, int64_t>) return std::format("i:{}", x);
                    else if constexpr (std::is_same_v<X, double>) return std::format("f:{}", x);
                    else if constexpr (std::is_same_v<X, ts::StrRef>) return std::format("s:{}", sc.str(x));
                    else {
                        std::string s = "a:";
                        for (uint32_t i = 0; i < x.count; ++i) s += std::format("{}{}", i ? "|" : "", sc.item(x, i));
                        return s;
                    }
                },
                e.value);
            r.values[std::format("{}.{}", e.section, e.key)] = v;
        },
        r.problems);
    return r;
}

std::size_t errors(const std::vector<mpvx::ConfigProblem>& ps) {
    return static_cast<std::size_t>(
        std::ranges::count_if(ps, [](const auto& p) { return p.severity == mpvx::Severity::Error; }));
}

// A non-default sample for every field, derived from the generated field table.
mpvx::FieldValue sample_for(const mpvx::FieldMeta& f, const mpvx::Config& defaults) {
    const mpvx::FieldValue def = mpvx::get_field(defaults, f.id);
    switch (f.kind) {
        case mpvx::SettingKind::Toggle:
            return !std::get<bool>(def);
        case mpvx::SettingKind::Segmented:
        case mpvx::SettingKind::Dropdown: {
            const std::size_t last = f.choice_names.size() - 1;
            return std::get<std::size_t>(def) == last ? std::size_t{0} : last;
        }
        case mpvx::SettingKind::Slider:
            return std::abs(std::get<double>(def) - f.max) < 1e-9 ? f.min : f.max;
        case mpvx::SettingKind::LanguageList:
            return std::vector<std::string>{"jpn", "eng"};
        case mpvx::SettingKind::Folder:
            return std::string("/tmp/mpvx \"quoted\" \\ path");
        case mpvx::SettingKind::Text:
            return std::string("custom \"text\" \\ value");
        case mpvx::SettingKind::RootList:
            return std::vector<std::string>{"/tmp/mpvx \"quoted\" \\ path", "/srv/videos",
                                            "gdrive://0123456789/folder/1AbC-d_E"};
        case mpvx::SettingKind::Button:
            return std::monostate{};
    }
    return std::monostate{};
}

// Test-only schema with a renamed key (cfg::was), for the migration test.
struct RenamedSection {
    [[=mpvx::cfg::label("Seek step"), =mpvx::cfg::range{1, 60, 1}, =mpvx::cfg::was("player.seek")]]
    int seek_step_s = 5;
};
struct MigrationRoot {
    RenamedSection playback;
};

} // namespace

TEST_CASE("Config default serializes to header only", "[config]") {
    const std::string s = mpvx::serialize_config(mpvx::Config{}, {});
    REQUIRE(s.ends_with("\nschema = 1\n"));
    REQUIRE(s.find('[') == std::string::npos);
    for (std::string_view line : std::views::split(s, '\n') | std::views::transform([](auto r) {
                                     return std::string_view(r.begin(), r.end());
                                 })) {
        REQUIRE((line.empty() || line.starts_with("#") || line == "schema = 1"));
    }
    const auto r = mpvx::parse_config(s);
    REQUIRE(r.problems.empty());
    REQUIRE(r.config == mpvx::Config{});
}

TEST_CASE("Every field round-trips", "[config][reflect]") {
    const mpvx::Config defaults{};
    mpvx::Config all{};
    std::size_t covered = 0;
    for (const mpvx::FieldMeta& f : mpvx::config_fields()) {
        if (f.kind == mpvx::SettingKind::Button) continue;
        INFO(std::format("{}.{}", f.section, f.key));
        const mpvx::FieldValue sample = sample_for(f, defaults);

        mpvx::Config one{};
        const auto res = mpvx::set_field(one, f.id, sample);
        REQUIRE(res.status == mpvx::SetStatus::Ok);
        REQUIRE_FALSE(mpvx::field_is_default(one, f.id));
        REQUIRE(mpvx::set_field(all, f.id, sample).status == mpvx::SetStatus::Ok);

        const std::string text = mpvx::serialize_config(one, {});
        REQUIRE(text.find(std::format("[{}]\n{} = ", f.section, f.key)) != std::string::npos);
        const auto back = mpvx::parse_config(text);
        REQUIRE_FALSE(mpvx::has_errors_or_warnings(back.problems));
        REQUIRE(mpvx::get_field(back.config, f.id) == sample);
        REQUIRE(back.config == one);
        ++covered;
    }
    REQUIRE(covered >= 19);

    const std::string text = mpvx::serialize_config(all, {});
    const auto back = mpvx::parse_config(text);
    REQUIRE(back.problems.empty());
    REQUIRE(back.config == all);
    REQUIRE(mpvx::all_fields_valid(back.config));
    REQUIRE(mpvx::serialize_config(back.config, back.passthrough) == text);
}

TEST_CASE("Field table is generated from the annotations", "[config][reflect]") {
    const auto& f = mpvx::config_fields()[field("playback", "seek_step_s")];
    REQUIRE(std::string_view(f.label) == "Seek step");
    REQUIRE(std::string_view(f.help) == "Left / Right arrows seek by this amount.");
    REQUIRE(std::string_view(f.unit) == "s");
    REQUIRE(f.kind == mpvx::SettingKind::Slider);
    REQUIRE(f.is_integer);
    REQUIRE(f.min == Catch::Approx(1.0));
    REQUIRE(f.max == Catch::Approx(60.0));
    REQUIRE(f.category == mpvx::Category::Playback);

    const auto& hw = mpvx::config_fields()[field("video", "hwdec")];
    REQUIRE(hw.kind == mpvx::SettingKind::Segmented);
    REQUIRE(hw.choice_names.size() == 4);
    REQUIRE(std::string_view(hw.choice_names[0]) == "auto-safe");
    REQUIRE(std::string_view(hw.choice_labels[0]) == "Auto (safe)");

    REQUIRE(mpvx::config_fields()[field("library", "clear_watch_history")].danger);
    REQUIRE(mpvx::config_fields()[field("library", "roots")].kind == mpvx::SettingKind::RootList);
    REQUIRE_FALSE(mpvx::find_config_field("library", "root").has_value());
    REQUIRE(mpvx::config_fields()[field("audio", "languages")].kind == mpvx::SettingKind::LanguageList);
    REQUIRE_FALSE(mpvx::find_config_field("playback", "nope").has_value());
    REQUIRE_FALSE(mpvx::find_config_field("video", "seek_step_s").has_value());

    mpvx::Config c{};
    c.playback.speed = 1.25;
    REQUIRE(mpvx::format_field_value(c, field("playback", "speed")) == "1.25×");
    REQUIRE(mpvx::format_field_value(c, field("playback", "seek_step_s")) == "5 s");
    REQUIRE(mpvx::format_field_value(c, field("video", "hwdec")) == "Auto (safe)");
}

// docs/android-port-spec.md §3.4: cfg::platforms hides a field where it doesn't exist.
TEST_CASE("Platform-only fields exist only on their platform", "[config][reflect]") {
    const auto field = mpvx::find_config_field("playback", "background_audio");
    const auto r = mpvx::parse_config("[playback]\nbackground_audio = true\n");
    if constexpr (mpvx::platform::caps::android) {
        REQUIRE(field.has_value());
        REQUIRE(mpvx::config_fields()[*field].kind == mpvx::SettingKind::Toggle);
        REQUIRE(r.config.playback.background_audio);
    } else {
        // Not in Settings, not read; the key is kept when the file is written back.
        REQUIRE_FALSE(field.has_value());
        REQUIRE_FALSE(r.config.playback.background_audio);
        REQUIRE(mpvx::serialize_config(r.config, r.passthrough).contains("background_audio = true"));
    }
}

TEST_CASE("Grammar: accepted subset", "[config][parse]") {
    const auto r = parse_raw(
        "# leading comment\r\n"
        "schema = 1\r\n"
        "[t]\r\n"
        "s = \"q\\\"b\\\\n\\n\\t\\u00e9\"  # trailing\r\n"
        "i = 1_000_000\n"
        "neg = -42\n"
        "pos = +7\n"
        "zero = 0\n"
        "f1 = 1.5\n"
        "f2 = 6.02e23\n"
        "f3 = -1E-3\n"
        "f4 = 3_000.000_1\n"
        "b = true\n"
        "c = false#x\n"
        "empty = []\n"
        "one = [\"a\"]\n"
        "multi = [\n"
        "  \"x\", # first\n"
        "  \"y\",\n"
        "]\n"
        "[ spaced ]\n"
        "k-e_y9 = \"v\"\n");
    REQUIRE(r.problems.empty());
    REQUIRE(r.values.at(".schema") == "i:1");
    REQUIRE(r.values.at("t.s") == "s:q\"b\\n\n\té");
    REQUIRE(r.values.at("t.i") == "i:1000000");
    REQUIRE(r.values.at("t.neg") == "i:-42");
    REQUIRE(r.values.at("t.pos") == "i:7");
    REQUIRE(r.values.at("t.zero") == "i:0");
    REQUIRE(r.values.at("t.f1") == "f:1.5");
    REQUIRE(r.values.at("t.f2") == "f:6.02e+23");
    REQUIRE(r.values.at("t.f3") == "f:-0.001");
    REQUIRE(r.values.at("t.f4") == "f:3000.0001");
    REQUIRE(r.values.at("t.b") == "true");
    REQUIRE(r.values.at("t.c") == "false");
    REQUIRE(r.values.at("t.empty") == "a:");
    REQUIRE(r.values.at("t.one") == "a:a");
    REQUIRE(r.values.at("t.multi") == "a:x|y");
    REQUIRE(r.values.at("spaced.k-e_y9") == "s:v");
}

TEST_CASE("Grammar: diagnostics with line:col", "[config][parse]") {
    struct Case {
        std::string_view name;
        std::string text;
        uint32_t line;
        uint32_t column;
    };
    const Case cases[] = {
        {"inline table", "[a]\nx = { y = 1 }\nok = 1\n", 2, 5},
        {"dotted key", "[a]\nx.y = 1\nok = 1\n", 2, 2},
        {"bad escape", "[a]\nx = \"a\\qb\"\nok = 1\n", 2, 7},
        {"unterminated string", "[a]\nx = \"abc\nok = 1\n", 2, 5},
        {"literal string", "[a]\nx = 'abc'\nok = 1\n", 2, 5},
        {"leading zero", "[a]\nx = 007\nok = 1\n", 2, 5},
        {"hex", "[a]\nx = 0x1F\nok = 1\n", 2, 5},
        {"inf", "[a]\nx = inf\nok = 1\n", 2, 5},
        {"integer overflow", "[a]\nx = 9223372036854775808\nok = 1\n", 2, 5},
        {"array of tables", "[[a]]\n[a]\nok = 1\n", 1, 1},
        {"mixed array", "[a]\nx = [\"a\", 1]\nok = 1\n", 2, 11},
        {"trailing garbage", "[a]\nx = 1 2\nok = 1\n", 2, 7},
        {"missing equals", "[a]\nx 1\nok = 1\n", 2, 3},
        {"control char", "[a]\nx = \"a\x01\"\nok = 1\n", 2, 7},
        {"multi-byte column", "[a]\né = 1\nok = 1\n", 2, 1},
        {"column counts code points", "[a]\nx = \"éé\" y\nok = 1\n", 2, 10},
    };
    for (const Case& c : cases) {
        INFO(c.name);
        const auto r = parse_raw(c.text);
        REQUIRE(r.problems.size() == 1);
        CHECK(r.problems[0].line == c.line);
        CHECK(r.problems[0].column == c.column);
        CHECK(r.values.count("a.ok") == 1);
    }

    SECTION("non-UTF-8 rejects the whole file") {
        const auto r = mpvx::parse_config("[playback]\nseek_step_s = 10\nx = \"\xff\"\n");
        REQUIRE(r.problems.size() == 1);
        REQUIRE(r.problems[0].line == 3);
        REQUIRE(r.problems[0].column == 6);
        REQUIRE(r.config == mpvx::Config{});
    }
    SECTION("unterminated array yields one problem and later statements load") {
        const auto r = parse_raw("[a]\nx = [\"a\",\n  \"b\"\n  \"c\",\n[b]\nok = 1\n");
        REQUIRE(r.problems.size() == 1);
        REQUIRE(r.problems[0].line == 4);
        REQUIRE(r.values.at("b.ok") == "i:1");
    }
    SECTION("duplicates are errors and the later value wins") {
        const auto r = mpvx::parse_config("[playback]\nseek_step_s = 10\nseek_step_s = 20\n[playback]\n");
        REQUIRE(errors(r.problems) == 2);
        REQUIRE(r.problems[0].line == 3);
        REQUIRE(r.problems[0].key == "playback.seek_step_s");
        REQUIRE(r.problems[1].line == 4);
        REQUIRE(r.config.playback.seek_step_s == 20);
    }
    SECTION("root key and table with the same name") {
        const auto r = parse_raw("a = 1\n[a]\n");
        REQUIRE(r.problems.size() == 1);
        REQUIRE(r.problems[0].line == 2);
    }
    SECTION("size limit, BOM and problem cap") {
        REQUIRE(parse_raw(std::string(300 * 1024, '#')).problems.size() == 1);
        REQUIRE(parse_raw("\xEF\xBB\xBF[a]\nok = 1\n").problems.empty());
        std::string bad;
        for (int i = 0; i < 150; ++i) bad += "x = \n";
        const auto r = parse_raw(bad);
        REQUIRE(r.problems.size() == 101);
        REQUIRE(r.problems.back().message.starts_with("too many problems"));
    }
}

TEST_CASE("Range clamp and enum names", "[config]") {
    auto r = mpvx::parse_config(
        "[playback]\nseek_step_s = 999\nspeed = 1.23\nvolume_step = 2.5\n"
        "[video]\nhwdec = \"auto-safe\"\naspect = \"21:9\"\n"
        "[interface]\nhud_hide_delay_ms = 2600\n");
    REQUIRE(r.config.playback.seek_step_s == 60);
    REQUIRE(r.config.playback.speed == Catch::Approx(1.25));
    REQUIRE(r.config.playback.volume_step == 5);  // a float for an int field keeps the default
    REQUIRE(r.config.video.hwdec == mpvx::HwdecMode::AutoSafe);
    REQUIRE(r.config.video.aspect == mpvx::AspectMode::Auto);
    REQUIRE(r.config.interface.hud_hide_delay_ms == 2500);
    std::map<std::string, mpvx::Severity> by_key;
    for (const auto& p : r.problems) by_key[p.key] = p.severity;
    REQUIRE(by_key.at("playback.seek_step_s") == mpvx::Severity::Warning);
    REQUIRE(by_key.at("playback.speed") == mpvx::Severity::Warning);
    REQUIRE(by_key.at("playback.volume_step") == mpvx::Severity::Error);
    REQUIRE(by_key.at("video.aspect") == mpvx::Severity::Error);
    REQUIRE(by_key.at("interface.hud_hide_delay_ms") == mpvx::Severity::Warning);
    REQUIRE(by_key.count("video.hwdec") == 0);

    REQUIRE(mpvx::parse_config("[video]\nhwdec = \"vaapi\"\n").config.video.hwdec == mpvx::HwdecMode::Vaapi);
    REQUIRE(mpvx::parse_config("[video]\naspect = \"16:9\"\n").config.video.aspect == mpvx::AspectMode::R16_9);
    const auto langs = mpvx::parse_config("[audio]\nlanguages = [\"JPN\", \"en\"]\n");
    REQUIRE(langs.config.audio.languages == std::vector<std::string>{"jpn", "en"});
    REQUIRE(mpvx::parse_config("[audio]\nlanguages = [\"japanese\"]\n").config.audio.languages.empty());

    mpvx::Config c{};
    const auto res = mpvx::set_field(c, field("playback", "seek_step_s"), 0.0);
    REQUIRE(res.status == mpvx::SetStatus::Adjusted);
    REQUIRE(c.playback.seek_step_s == 1);
    REQUIRE(mpvx::set_field(c, field("video", "hwdec"), std::size_t{9}).status == mpvx::SetStatus::Invalid);
    REQUIRE(mpvx::set_field(c, field("video", "hwdec"), true).status == mpvx::SetStatus::Invalid);
}

TEST_CASE("Builtin theme config round-trip and fallback", "[config][themes]") {
    const auto parsed = mpvx::parse_config(
        "[interface]\nappearance = \"light\"\ndark_theme = \"nord\"\nlight_theme = \"solarized-light\"\n");
    REQUIRE_FALSE(mpvx::has_errors_or_warnings(parsed.problems));
    REQUIRE(parsed.config.interface.appearance == mpvx::Appearance::Light);
    REQUIRE(parsed.config.interface.dark_theme == mpvx::DarkTheme::Nord);
    REQUIRE(parsed.config.interface.light_theme == mpvx::LightTheme::SolarizedLight);

    const std::string saved = mpvx::serialize_config(parsed.config, parsed.passthrough);
    REQUIRE(saved.find("dark_theme = \"nord\"\n") != std::string::npos);
    REQUIRE(saved.find("light_theme = \"solarized-light\"\n") != std::string::npos);

    const auto bad = mpvx::parse_config("[interface]\ndark_theme = \"nonexistent\"\nlight_theme = \"nope\"\n");
    REQUIRE(mpvx::has_errors_or_warnings(bad.problems));
    REQUIRE(bad.config.interface.dark_theme == mpvx::DarkTheme::Obsidian);
    REQUIRE(bad.config.interface.light_theme == mpvx::LightTheme::Alabaster);
}

TEST_CASE("Passthrough survives save", "[config]") {
    const auto r = mpvx::parse_config(
        "schema = 1\nfuture_root = 7\n[playback]\nseek_step_s = 10\nfuture_key = [\"a\", # c\n  \"b\"]\n"
        "[future_table]\nx = \"y\"\nx = \"z\"\n");
    REQUIRE(r.passthrough.size() == 3);
    const std::string s = mpvx::serialize_config(r.config, r.passthrough);
    REQUIRE(s.find("future_root = 7\n") != std::string::npos);
    REQUIRE(s.find("[playback]\nseek_step_s = 10\nfuture_key = [\"a\", # c\n  \"b\"]\n") != std::string::npos);
    REQUIRE(s.find("[future_table]\nx = \"z\"\n") != std::string::npos);
    const auto r2 = mpvx::parse_config(s);
    REQUIRE_FALSE(mpvx::has_errors_or_warnings(r2.problems));
    REQUIRE(r2.passthrough == r.passthrough);
    REQUIRE(mpvx::serialize_config(r2.config, r2.passthrough) == s);
}

TEST_CASE("Newer schema is read-only", "[config]") {
    TempDir tmp("schema");
    const auto path = tmp.path / "config.toml";
    write_all(path, "schema = 99\n[playback]\nseek_step_s = 10\n");
    const auto r = mpvx::load_config(path);
    REQUIRE(r.mode.read_only);
    REQUIRE(r.config.playback.seek_step_s == 10);

    ensure_slint_testing_backend();
    auto store = std::make_shared<mpvx::ConfigStore>(r, path);
    auto library = std::make_shared<mpvx::LibraryService>();
    mpvx::app::ConfigPersistence persistence(store, library);
    REQUIRE(store->set(field("playback", "seek_step_s"), 20.0).status == mpvx::SetStatus::Ok);
    persistence.flush();
    REQUIRE(persistence.writes_issued() == 0);
    REQUIRE(read_text(path) == "schema = 99\n[playback]\nseek_step_s = 10\n");
}

TEST_CASE("Migration aliases", "[config]") {
    MigrationRoot root{};
    ts::Scratch sc;
    std::vector<mpvx::ConfigProblem> syntax;
    std::vector<mpvx::ConfigProblem> semantic;
    std::vector<mpvx::PassthroughEntry> pt;
    mpvx::schema::Binder<MigrationRoot> binder{root, sc, semantic, pt};
    ts::parse("[player]\nseek = 12\n", sc, binder, syntax);
    REQUIRE(syntax.empty());
    REQUIRE(root.playback.seek_step_s == 12);
    REQUIRE(pt.empty());
    REQUIRE(semantic.size() == 1);
    REQUIRE(semantic[0].severity == mpvx::Severity::Warning);
    REQUIRE(semantic[0].message.starts_with("renamed to playback.seek_step_s"));
    std::string out;
    mpvx::schema::write_sections(root, pt, out);
    REQUIRE(out == "\n[playback]\nseek_step_s = 12\n");
}

TEST_CASE("A failed atomic write reports it, keeps the target and leaves no temp file", "[config][io]") {
    TempDir tmp("atomic_fail");
    const auto target = tmp.path / "occupied";
    std::filesystem::create_directories(target / "child");  // a file can't replace a non-empty directory

    REQUIRE_FALSE(mpvx::write_file_atomic(target, "data"));
    REQUIRE_FALSE(mpvx::write_private_file_atomic(target, "data"));
    REQUIRE(std::filesystem::is_directory(target / "child"));
    REQUIRE(std::distance(std::filesystem::directory_iterator(tmp.path), {}) == 1);
}

TEST_CASE("A private atomic write is owner-only and replaces a symlink", "[config][io]") {
    using std::filesystem::perms;
    TempDir tmp("private");
    const auto path = tmp.path / "new-dir" / "secrets.json";
    REQUIRE(mpvx::write_private_file_atomic(path, "one"));
    REQUIRE(std::filesystem::status(path).permissions() == (perms::owner_read | perms::owner_write));

    // A file that was readable by others is tightened, unlike with write_file_atomic.
    std::filesystem::permissions(path, perms::owner_all | perms::group_read | perms::others_read);
    REQUIRE(mpvx::write_private_file_atomic(path, "two"));
    REQUIRE(std::filesystem::status(path).permissions() == (perms::owner_read | perms::owner_write));

    const auto elsewhere = tmp.path / "elsewhere";
    write_all(elsewhere, "untouched");
    std::filesystem::remove(path);
    std::filesystem::create_symlink(elsewhere, path);
    REQUIRE(mpvx::write_private_file_atomic(path, "three"));
    REQUIRE_FALSE(std::filesystem::is_symlink(path));
    REQUIRE(read_text(path) == "three");
    REQUIRE(read_text(elsewhere) == "untouched");
}

TEST_CASE("Atomic write keeps symlink", "[config][io]") {
    TempDir tmp("symlink");
    const auto target_dir = tmp.path / "dotfiles";
    std::filesystem::create_directories(target_dir);
    const auto target = target_dir / "mpvx.toml";
    write_all(target, "old\n");
    const auto link = tmp.path / "config.toml";
    std::filesystem::create_symlink(target, link);

    REQUIRE(mpvx::write_file_atomic(link, "new\n"));
    REQUIRE(std::filesystem::is_symlink(link));
    REQUIRE(read_text(target) == "new\n");
    REQUIRE_FALSE(std::filesystem::exists(target_dir / "mpvx.toml.tmp"));

    SECTION("a file with problems is kept once as config.toml.bak") {
        const auto path = tmp.path / "plain.toml";
        const std::string original = "[playback]\nseek_step_s = 999\nbroken =\n";
        write_all(path, original);
        auto loaded = mpvx::load_config(path);
        REQUIRE(mpvx::has_errors_or_warnings(loaded.problems));
        ensure_slint_testing_backend();
        auto store = std::make_shared<mpvx::ConfigStore>(std::move(loaded), path);
        auto library = std::make_shared<mpvx::LibraryService>();
        mpvx::app::ConfigPersistence persistence(store, library);

        REQUIRE(store->set(field("playback", "seek_step_s"), 10.0).status == mpvx::SetStatus::Ok);
        persistence.flush();
        REQUIRE(read_text(tmp.path / "plain.toml.bak") == original);
        REQUIRE(mpvx::parse_config(read_text(path)).config.playback.seek_step_s == 10);

        write_all(tmp.path / "plain.toml.bak", "kept\n");
        REQUIRE(store->set(field("playback", "seek_step_s"), 11.0).status == mpvx::SetStatus::Ok);
        persistence.flush();
        REQUIRE(read_text(tmp.path / "plain.toml.bak") == "kept\n");
        REQUIRE(persistence.writes_issued() == 2);
    }
}

TEST_CASE("Missing config file loads defaults without writing", "[config][io]") {
    TempDir tmp("missing");
    const auto path = tmp.path / "sub" / "config.toml";
    const auto r = mpvx::load_config(path);
    REQUIRE_FALSE(r.file_existed);
    REQUIRE(r.problems.empty());
    REQUIRE_FALSE(r.mode.read_only);
    REQUIRE(r.config == mpvx::Config{});
    REQUIRE_FALSE(std::filesystem::exists(path));
}

TEST_CASE("XDG config dir resolution", "[config][io][linux]") {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && xdg[0] != '\0') {
        REQUIRE(mpvx::resolve_xdg_config_dir("/home/x") == std::filesystem::path(xdg) / "mpvx");
    } else {
        REQUIRE(mpvx::resolve_xdg_config_dir("/home/x") == std::filesystem::path("/home/x/.config/mpvx"));
    }
}

TEST_CASE("State round-trips sparsely", "[config][state]") {
    mpvx::State s{};
    REQUIRE(mpvx::serialize_state(s).find('[') == std::string::npos);
    s.player.volume = 72.5;
    s.interface.sidebar_open = false;
    s.mini.corner = mpvx::Corner::TopLeft;
    s.window = {1440, 900, true};
    const std::string text = mpvx::serialize_state(s);
    REQUIRE(text.find("[mini]\ncorner = \"top-left\"\n") != std::string::npos);
    const auto back = mpvx::parse_state(text);
    REQUIRE(back.problems.empty());
    REQUIRE(back.state == s);
}

TEST_CASE("ConfigStore set, reset and replace notify and mark dirty", "[config][store]") {
    mpvx::ConfigStore store(mpvx::parse_config(""), "/nonexistent/config.toml");
    std::vector<mpvx::FieldId> changed;
    int dirty_calls = 0;
    store.on_changed = [&](mpvx::FieldId id) { changed.push_back(id); };
    store.on_dirty = [&] { ++dirty_calls; };

    const auto seek = field("playback", "seek_step_s");
    REQUIRE(store.set(seek, 5.0).status == mpvx::SetStatus::Ok);  // unchanged: no notification
    REQUIRE(changed.empty());
    REQUIRE(store.set(seek, 12.0).status == mpvx::SetStatus::Ok);
    REQUIRE(changed == std::vector<mpvx::FieldId>{seek});
    REQUIRE(store.dirty());
    REQUIRE(store.set(field("video", "hwdec"), std::size_t{99}).status == mpvx::SetStatus::Invalid);
    REQUIRE(changed.size() == 1);

    const mpvx::Config snapshot = store.config();
    store.reset_all();
    REQUIRE(store.config() == mpvx::Config{});
    store.replace(snapshot);
    REQUIRE(store.config().playback.seek_step_s == 12);
    store.reset(seek);
    REQUIRE(store.config().playback.seek_step_s == 5);
    REQUIRE(dirty_calls == 4);
    const std::string text = store.take_serialized();
    REQUIRE_FALSE(store.dirty());
    REQUIRE(text.find('[') == std::string::npos);
}

TEST_CASE("Player options follow the config", "[config]") {
    mpvx::Config c{};
    c.video.hwdec = mpvx::HwdecMode::Vaapi;
    c.audio.languages = {"jpn", "eng"};
    c.subtitles.visible = false;
    c.playback.volume_max = mpvx::VolumeMax::Normal;
    mpvx::State s{};
    s.player.volume = 140.0;
    const auto o = mpvx::app::player_options(c, s);
    REQUIRE(o.hwdec == "vaapi");
    REQUIRE(o.alang == "jpn,eng");
    REQUIRE_FALSE(o.sub_visible);
    REQUIRE(o.sub_auto == "exact");
    REQUIRE(o.volume_max == Catch::Approx(100.0));
    REQUIRE(o.volume == Catch::Approx(100.0));
    c.playback.remember_volume = false;
    REQUIRE(mpvx::app::player_options(c, s).volume == Catch::Approx(100.0));
}

TEST_CASE("Config benchmarks", "[!benchmark][config]") {
    std::string typical = mpvx::serialize_config(mpvx::Config{}, {});
    mpvx::Config all{};
    for (const auto& f : mpvx::config_fields()) {
        if (f.kind != mpvx::SettingKind::Button) (void)mpvx::set_field(all, f.id, sample_for(f, mpvx::Config{}));
    }
    typical = mpvx::serialize_config(all, {});
    while (typical.size() < 1024) typical += "# padding comment line for a typical file size\n";

    std::string worst = "[future]\n";
    for (int i = 0; worst.size() < 250 * 1024; ++i) worst += std::format("key_{} = [\"jpn\", \"eng\", \"fra\"]\n", i);

    BENCHMARK("parse_config typical 1 KB") { return mpvx::parse_config(typical); };
    BENCHMARK("parse_config worst case 250 KiB") { return mpvx::parse_config(worst); };
    BENCHMARK("serialize_config all fields non-default") { return mpvx::serialize_config(all, {}); };
}

// --- Library roots ----------------------------------------------------------------------------

TEST_CASE("library.root migrates to library.roots", "[config][roots]") {
    SECTION("legacy key alone") {
        const auto r = mpvx::parse_config("[library]\nroot = \"/home/u/Videos/\"\n");
        REQUIRE(r.config.library.roots == std::vector<std::string>{"/home/u/Videos"});
        REQUIRE_FALSE(mpvx::has_errors_or_warnings(r.problems));  // Info only: no toast, no .bak
        REQUIRE(std::ranges::any_of(r.problems, [](const auto& p) {
            return p.key == "library.root" && p.severity == mpvx::Severity::Info &&
                   p.message.find("moved library.root to library.roots") != std::string::npos;
        }));
        // The writer emits only `roots`.
        const std::string out = mpvx::serialize_config(r.config, r.passthrough);
        REQUIRE(out.find("roots = [\"/home/u/Videos\"]") != std::string::npos);
        REQUIRE(out.find("\nroot =") == std::string::npos);
    }
    SECTION("roots wins over root, in either order") {
        for (const char* text : {"[library]\nroot = \"/a\"\nroots = [\"/b\"]\n", "[library]\nroots = [\"/b\"]\nroot = \"/a\"\n"}) {
            const auto r = mpvx::parse_config(text);
            REQUIRE(r.config.library.roots == std::vector<std::string>{"/b"});
            REQUIRE_FALSE(mpvx::has_errors_or_warnings(r.problems));
        }
    }
    SECTION("empty legacy root stays the default") {
        const auto r = mpvx::parse_config("[library]\nroot = \"\"\n");
        REQUIRE(r.config.library.roots.empty());
    }
}

TEST_CASE("Library roots are normalized", "[config][roots]") {
    std::vector<std::string> roots{" /srv/videos/ ", "/srv/videos/anime", "relative/path", "",
                                   "/srv/videos", "gdrive://123/root", "gdrive://123/root",
                                   "gdrive://123/file/abc", "gdrive://12 3/root", "/srv/other"};
    std::string msg;
    REQUIRE(mpvx::normalize_library_roots(roots, msg));
    REQUIRE(roots == std::vector<std::string>{"/srv/videos", "gdrive://123/root", "/srv/other"});
    REQUIRE(msg.find("already included in \"/srv/videos\"") != std::string::npos);
    REQUIRE(msg.find("\"relative/path\" is not an absolute folder path") != std::string::npos);
    REQUIRE(msg.find("is listed twice") != std::string::npos);

    // A parent listed after its child still wins.
    std::vector<std::string> nested{"/a/b", "/a"};
    msg.clear();
    REQUIRE(mpvx::normalize_library_roots(nested, msg));
    REQUIRE(nested == std::vector<std::string>{"/a"});

    // Idempotent; spelling-only changes are silent.
    std::vector<std::string> clean{"/x/y/", "/z/./w"};
    msg.clear();
    REQUIRE(mpvx::normalize_library_roots(clean, msg));
    REQUIRE(clean == std::vector<std::string>{"/x/y", "/z/w"});
    REQUIRE(msg.empty());

    std::vector<std::string> many;
    for (int i = 0; i < 40; ++i) many.push_back(std::format("/r{}", i));
    msg.clear();
    REQUIRE(mpvx::normalize_library_roots(many, msg));
    REQUIRE(many.size() == mpvx::kMaxLibraryRoots);
    REQUIRE(msg.find("at most 32") != std::string::npos);

    const std::vector<std::string> existing{"/srv/videos", "gdrive://123/root"};
    REQUIRE(mpvx::library_root_container(existing, "/srv/videos/anime/") == "/srv/videos");
    REQUIRE(mpvx::library_root_container(existing, "/srv/videos") == "/srv/videos");
    REQUIRE_FALSE(mpvx::library_root_container(existing, "/srv/videos2").has_value());
    REQUIRE(mpvx::library_root_container(existing, "gdrive://123/root") == "gdrive://123/root");
    REQUIRE_FALSE(mpvx::library_root_container(existing, "gdrive://456/root").has_value());
}

TEST_CASE("Android folder URIs are valid library roots and kept verbatim", "[config][roots][regression]") {
    const std::string movies = "content://com.android.externalstorage.documents/tree/primary%3AMovies";
    const std::string nested = "content://com.android.externalstorage.documents/tree/primary%3AMovies%2FAnime";
    std::vector<std::string> roots{" " + movies + " ", "/srv/videos", movies, nested, "content://", "http://example.com/x"};
    std::string msg;
    REQUIRE(mpvx::normalize_library_roots(roots, msg));
    REQUIRE(roots == std::vector<std::string>{movies, "/srv/videos", nested});
    REQUIRE(msg.find("is listed twice") != std::string::npos);
    REQUIRE(mpvx::library_root_container(roots, movies) == movies);
    const auto r = mpvx::parse_config(std::format("[library]\nroots = [\"{}\"]\n", movies));
    REQUIRE(r.config.library.roots == std::vector<std::string>{movies});
    REQUIRE_FALSE(mpvx::has_errors_or_warnings(r.problems));
}

TEST_CASE("Library folders of an unknown plugin are kept", "[config][roots][plugin]") {
    // §12.3: plugins.json was lost, or config.toml came from another computer.
    const auto r = mpvx::parse_config("[library]\nroots = [\"foo://s1/folder/abc\", \"/ok\", \"foo://s1/a b\", \"ytdl://x\"]\n");
    REQUIRE(r.config.library.roots == std::vector<std::string>{"foo://s1/folder/abc", "/ok"});
    REQUIRE(mpvx::is_valid_library_root("foo://s1/folder/abc"));
    REQUIRE_FALSE(mpvx::is_valid_library_root("foo://s1//abc"));
    REQUIRE_FALSE(mpvx::library_root_container(r.config.library.roots, "foo://s1/folder").has_value());
}

TEST_CASE("Bad library roots in the file drop only themselves", "[config][roots]") {
    const auto r = mpvx::parse_config("[library]\nroots = [\"/ok\", \"nope\", \"/ok/sub\"]\n");
    REQUIRE(r.config.library.roots == std::vector<std::string>{"/ok"});
    REQUIRE(errors(r.problems) == 0);
    REQUIRE(mpvx::has_errors_or_warnings(r.problems));  // a Warning names what was dropped
    REQUIRE(mpvx::all_fields_valid(r.config));
}

TEST_CASE("Watch history and resume config fields round-trip, clamp ranges, and hot-reload into LibraryService",
          "[config][watch_history]") {
    const std::string toml =
        "[playback]\n"
        "resume = false\n"
        "resume_rewind_s = 7\n"
        "resume_start_pct = 10\n"
        "resume_start_cap_s = 90\n"
        "watched_end_pct = 8\n"
        "watched_end_cap_s = 180\n"
        "\n"
        "[library]\n"
        "record_watch_history = false\n"
        "capture_playback_frames = false\n"
        "max_history_entries = 2500\n"
        "history_flush_interval_s = 25\n";

    const auto loaded = mpvx::parse_config(toml);
    REQUIRE_FALSE(mpvx::has_errors_or_warnings(loaded.problems));
    CHECK_FALSE(loaded.config.playback.resume);
    CHECK(loaded.config.playback.resume_rewind_s == 7);
    CHECK(loaded.config.playback.resume_start_pct == 10);
    CHECK(loaded.config.playback.resume_start_cap_s == 90);
    CHECK(loaded.config.playback.watched_end_pct == 8);
    CHECK(loaded.config.playback.watched_end_cap_s == 180);
    CHECK_FALSE(loaded.config.library.record_watch_history);
    CHECK_FALSE(loaded.config.library.capture_playback_frames);
    CHECK(loaded.config.library.max_history_entries == 2500);
    CHECK(loaded.config.library.history_flush_interval_s == 25);

    const std::string back_text = mpvx::serialize_config(loaded.config, {});
    const auto back = mpvx::parse_config(back_text);
    REQUIRE(back.config == loaded.config);

    // Out-of-range values clamp cleanly
    const auto clamped = mpvx::parse_config(
        "[playback]\n"
        "resume_rewind_s = 999\n"
        "resume_start_pct = 80\n"
        "watched_end_pct = 0\n"
        "[library]\n"
        "max_history_entries = 5\n"
        "history_flush_interval_s = 2\n");
    CHECK(clamped.config.playback.resume_rewind_s == 15);
    CHECK(clamped.config.playback.resume_start_pct == 25);
    CHECK(clamped.config.playback.watched_end_pct == 1);
    CHECK(clamped.config.library.max_history_entries == 100);
    CHECK(clamped.config.library.history_flush_interval_s == 5);
    CHECK(mpvx::all_fields_valid(clamped.config));

    // ConfigBridge -> LibraryService live policy propagation
    const mpvx::WatchHistoryConfig whc = mpvx::app::watch_history_config(loaded.config);
    CHECK_FALSE(whc.resume_enabled);
    CHECK_FALSE(whc.record_watch_history);
    CHECK_FALSE(whc.capture_playback_frames);
    CHECK(whc.max_history_entries == 2500);
    CHECK(whc.history_flush_interval_ms == 25000);
    CHECK(whc.policy.start_ratio == Catch::Approx(0.10));
    CHECK(whc.policy.start_max_sec == Catch::Approx(90.0));
    CHECK(whc.policy.end_ratio == Catch::Approx(0.08));
    CHECK(whc.policy.end_max_sec == Catch::Approx(180.0));

    mpvx::LibraryService lib;
    lib.set_watch_history_config(whc);
    CHECK(lib.watch_history_config() == whc);
}

// --- [plugin-<id>] (docs/plugin-system-spec.md §10.3) -------------------------------------------

TEST_CASE("Plugin tables: read and changed without touching what mpvx doesn't know", "[config][plugin]") {
    const std::string text = "schema = 1\n\n[plugin-gdrive]\nenabled = false\nsave_container = \"mkv\"\n\n"
                             "[plugin-gone]\nlist = [\"a\", \"b\"]\n";
    auto loaded = mpvx::parse_config(text);
    REQUIRE(loaded.problems.empty());  // not even as unknown keys
    mpvx::ConfigStore store(std::move(loaded), "/nonexistent/config.toml");
    REQUIRE(store.plugin_switches() == std::map<std::string, bool>{{"gdrive", false}});

    store.set_plugin_enabled("gdrive", false);
    REQUIRE_FALSE(store.dirty());
    store.set_plugin_enabled("gdrive", true);
    REQUIRE(store.dirty());
    store.set_plugin_enabled("mcp", false);
    REQUIRE(store.plugin_switches() == std::map<std::string, bool>{{"gdrive", true}, {"mcp", false}});
    const std::string saved = store.take_serialized();
    REQUIRE(saved.contains("[plugin-gdrive]\nenabled = true\nsave_container = \"mkv\"\n"));
    REQUIRE(saved.contains("[plugin-gone]\nlist = [\"a\", \"b\"]\n"));
    REQUIRE(saved.contains("[plugin-mcp]\nenabled = false\n"));

    store.reset_all();
    REQUIRE(store.plugin_switches().size() == 2);
}

TEST_CASE("Plugin tables: a switch that isn't true or false is reported and dropped", "[config][plugin]") {
    auto loaded = mpvx::parse_config("[plugin-gdrive]\nenabled = \"no\"\nkept = 1\n");
    REQUIRE(loaded.problems.size() == 1);
    REQUIRE(loaded.problems[0].key == "plugin-gdrive.enabled");
    REQUIRE(loaded.problems[0].line == 2);
    REQUIRE(loaded.problems[0].severity == mpvx::Severity::Error);
    mpvx::ConfigStore store(std::move(loaded), "/nonexistent/config.toml");
    REQUIRE(store.plugin_switches().empty());
    REQUIRE_FALSE(store.take_serialized().contains("enabled"));
}

TEST_CASE("ConfigStore: a path that isn't UTF-8 doesn't cost the rest of the file", "[config][plugin]") {
    mpvx::ConfigStore store(mpvx::parse_config("[playback]\nseek_step_s = 10\n"), "/nonexistent/config.toml");
    store.set_plugin_enabled("bar", false);
    store.set_plugin_value("foo", "dir", std::string("/videos/caf\xE9/\xE2\x82/é"));  // from an old computer, and cut off
    auto loaded = mpvx::parse_config(store.take_serialized());
    REQUIRE(loaded.problems.empty());
    REQUIRE(loaded.config == store.config());
    const mpvx::ConfigStore reread(std::move(loaded), "/nonexistent/config.toml");
    REQUIRE_FALSE(reread.plugin_switches().at("bar"));
    REQUIRE(reread.plugin_values().at("foo").at("dir") == mpvx::ConfigStore::PluginValue(std::string("/videos/caf\uFFFD/\uFFFD\uFFFD/é")));
}

TEST_CASE("Plugin tables: values survive saving, and lists stay as they are", "[config][plugin]") {
    using Values = mpvx::ConfigStore::PluginValues;
    mpvx::ConfigStore store(mpvx::parse_config("[plugin-foo]\nenabled = true\nn = 3\nlist = [\"a\"]\n"), "/nonexistent/config.toml");
    REQUIRE(store.plugin_values().at("foo") == Values{{"n", 3.0}});  // no switch, no list

    const Values wanted{{"n", 0.1}, {"big", 1e300}, {"on", true}, {"text", std::string("a \"b\" \\ \n\t é")}, {"empty", std::string()}};
    for (const auto& [key, value] : wanted) store.set_plugin_value("foo", key, value);
    REQUIRE(store.dirty());
    const std::string saved = store.take_serialized();
    REQUIRE(saved.contains("enabled = true\n"));
    REQUIRE(saved.contains("list = [\"a\"]\n"));
    auto again = mpvx::parse_config(saved);
    REQUIRE(again.problems.empty());
    mpvx::ConfigStore reread(std::move(again), "/nonexistent/config.toml");
    REQUIRE(reread.plugin_values().at("foo") == wanted);

    reread.set_plugin_value("foo", "n", 0.1);  // no change
    REQUIRE_FALSE(reread.dirty());
    reread.set_plugin_value("foo", "n", std::nullopt);
    REQUIRE(reread.dirty());
    REQUIRE_FALSE(reread.plugin_values().at("foo").contains("n"));
}

TEST_CASE("Plugin shortcuts: kept without the plugin, and checked like the others", "[config][plugin][keybinds]") {
    const auto chord = [](std::string_view text) { return mpvx::parse_chord(text).value(); };
    auto loaded = mpvx::parse_config("[keybinds]\nplugin-foo_go = [\"Ctrl+Shift+Z\", \"nonsense+\"]\nplugin-foo_off = []\nplugin-foo_bad = 3\n");
    REQUIRE(loaded.problems.size() == 2);
    REQUIRE(loaded.problems[0].key == "keybinds.plugin-foo_go");
    REQUIRE(loaded.problems[1].key == "keybinds.plugin-foo_bad");
    mpvx::ConfigStore store(std::move(loaded), "/nonexistent/config.toml");
    REQUIRE(store.plugin_keybind("plugin-foo_go") == mpvx::Bindings{chord("Ctrl+Shift+Z")});
    REQUIRE(store.plugin_keybind("plugin-foo_off") == mpvx::Bindings{});  // no shortcut, on purpose
    REQUIRE(store.plugin_keybind("plugin-foo_bad") == std::nullopt);
    REQUIRE(store.plugin_keybind("plugin-foo_other") == std::nullopt);

    int changes = 0;
    store.on_keymap_changed = [&] { ++changes; };
    store.set_plugin_keybind("plugin-foo_off", mpvx::Bindings{});
    REQUIRE(changes == 0);
    store.set_plugin_keybind("plugin-foo_off", mpvx::Bindings{chord("Ctrl+B")});
    store.set_plugin_keybind("plugin-foo_go", std::nullopt);
    REQUIRE(changes == 2);
    mpvx::ConfigStore reread(mpvx::parse_config(store.take_serialized()), "/nonexistent/config.toml");
    REQUIRE(reread.plugin_keybind("plugin-foo_off") == mpvx::Bindings{chord("Ctrl+B")});
    REQUIRE(reread.plugin_keybind("plugin-foo_go") == std::nullopt);
}

TEST_CASE("The settings of mpvx's own Google Drive are copied to the plugin once", "[config][plugin][legacy]") {
    const std::string toml =
        "[subtitles]\n"
        "languages = [\"en\", \"pt\"]\n"
        "\n"
        "[cloud]\n"
        "enabled = false\n"
        "save_container = \"mp4\"\n"
        "max_active_transfers = 2\n"
        "staging_dir = \"/mnt/big\"\n"
        "cookies_from_browser = \"firefox\"\n";
    using Value = mpvx::ConfigStore::PluginValue;
    const auto browser = [](const mpvx::ConfigStore& s) { return s.config().browser_sign_in.browser; };

    auto loaded = mpvx::parse_config(toml);
    REQUIRE(loaded.problems.empty());  // the old table is nothing to report
    mpvx::ConfigStore store(std::move(loaded), "/nonexistent-mpvx-test/config.toml");
    store.take_over_cloud_settings(true);
    const mpvx::ConfigStore::PluginValues want{{"save_container", Value(std::string("mp4"))},
                                               {"max_active_transfers", Value(2.0)},
                                               {"staging_dir", Value(std::string("/mnt/big"))},
                                               {"subtitle_languages", Value(std::string("en, pt"))}};
    REQUIRE(store.plugin_values().at("gdrive") == want);
    REQUIRE(store.plugin_switches().empty());
    REQUIRE(browser(store) == mpvx::SignInBrowser::Firefox);
    REQUIRE(store.dirty());

    // What the user changes afterwards stays, also after the next start. An older mpvx finds its table.
    REQUIRE(store.set(*mpvx::find_config_field("browser_sign_in", "browser"), std::size_t{0}).status != mpvx::SetStatus::Invalid);
    store.set_plugin_value("gdrive", "staging_dir", std::nullopt);
    const std::string saved = store.take_serialized();
    REQUIRE(saved.contains("cookies_from_browser = \"firefox\""));
    mpvx::ConfigStore next(mpvx::parse_config(saved), "/nonexistent-mpvx-test/config.toml");
    next.take_over_cloud_settings(true);
    REQUIRE(browser(next) == mpvx::SignInBrowser::None);
    REQUIRE_FALSE(next.plugin_values().at("gdrive").contains("staging_dir"));
    REQUIRE_FALSE(next.dirty());

    // Someone who never had Google Drive gets nothing about it in the file.
    mpvx::ConfigStore other(mpvx::parse_config("[subtitles]\nlanguages = [\"en\"]\n"), "/nonexistent-mpvx-test/config.toml");
    other.take_over_cloud_settings(false);
    REQUIRE_FALSE(other.dirty());
    // With accounts but only default settings, the languages still count.
    other.take_over_cloud_settings(true);
    REQUIRE(other.plugin_values().at("gdrive").size() == 1);

    // Values that the plugin has, and a browser that is chosen, stay. So does what isn't known.
    mpvx::ConfigStore mixed(mpvx::parse_config("[browser_sign_in]\nbrowser = \"chrome\"\n\n[cloud]\nsave_container = \"mp4\"\ncookies_from_browser = 5\n\n"
                                               "[plugin-gdrive]\nsave_container = \"mkv\"\n"),
                            "/nonexistent-mpvx-test/config.toml");
    mixed.take_over_cloud_settings(true);
    REQUIRE(browser(mixed) == mpvx::SignInBrowser::Chrome);
    REQUIRE(mixed.plugin_values().at("gdrive").at("save_container") == Value(std::string("mkv")));
}
