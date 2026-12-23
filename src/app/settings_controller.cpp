#include "app/settings_controller.hpp"

#include "mpvx/cloud_uri.hpp"
#include "mpvx/core.hpp"
#include "mpvx/format_bytes.hpp"
#include "mpvx/reflect.hpp"
#include "mpvx/remote_uri.hpp"

#include <mpv/client.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>
#include <ranges>

namespace mpvx::app {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool contains_ci(std::string_view haystack, std::string_view needle_lower) {
    return lower(haystack).find(needle_lower) != std::string::npos;
}

std::optional<SettingsPage> page_of(Category c) { return enum_from_name<SettingsPage>(enum_name(c)); }

std::string page_label(SettingsPage p) {
    switch (p) {
        case SettingsPage::Overview: return "Settings";
        case SettingsPage::MiniPlayer: return "Mini Player";
        case SettingsPage::General:
        case SettingsPage::Playback:
        case SettingsPage::Video:
        case SettingsPage::Audio:
        case SettingsPage::Subtitles:
        case SettingsPage::Library:
        case SettingsPage::Cloud:
        case SettingsPage::Plugins:
        case SettingsPage::Keybinds:
        case SettingsPage::About:
            return std::string(enum_name(p));
    }
    return std::string(enum_name(p));
}

bool is_field_page(SettingsPage p) {
    return p != SettingsPage::Overview && p != SettingsPage::Keybinds && p != SettingsPage::About;
}

std::vector<std::string> split_languages(std::string_view text) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : text) {
        if (c == ',' || c == ' ' || c == '\t' || c == ';') {
            if (!cur.empty()) out.push_back(std::exchange(cur, {}));
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

std::string build_string() {
    std::string gcc = __VERSION__;
    if (auto sp = gcc.find(' '); sp != std::string::npos) gcc.resize(sp);
    const unsigned long api = mpv_client_api_version();
    return std::format("{} {} · GCC {} · Slint {} · libmpv API {}.{}", APP_NAME, APP_VERSION, gcc, SLINT_VERSION_STRING,
                       api >> 16, api & 0xffff);
}

std::string_view severity_name(Severity s) {
    switch (s) {
        case Severity::Error: return "error";
        case Severity::Warning: return "warning";
        case Severity::Info: return "info";
    }
    return "info";
}

constexpr std::array<SettingsPage, 8> kFieldPages = {SettingsPage::General,   SettingsPage::Playback,  SettingsPage::Video,
                                                     SettingsPage::Audio,     SettingsPage::Subtitles, SettingsPage::Library,
                                                     SettingsPage::Cloud,     SettingsPage::MiniPlayer};

} // namespace

std::shared_ptr<SettingsController> SettingsController::install(const slint::ComponentHandle<MainWindow>& ui,
                                                                std::shared_ptr<ConfigStore> store,
                                                                std::shared_ptr<ConfigPersistence> persistence,
                                                                SettingsRuntime runtime) {
    std::shared_ptr<SettingsController> self(new SettingsController(
        slint::ComponentWeakHandle(ui), std::move(store), std::move(persistence), std::move(runtime)));
    if (auto locked = self->ui_.lock()) self->wire(**locked);  // non-const access for the setters
    return self;
}

SettingsController::SettingsController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<ConfigStore> store,
                                       std::shared_ptr<ConfigPersistence> persistence, SettingsRuntime runtime)
    : ui_(std::move(ui))
    , store_(std::move(store))
    , persistence_(std::move(persistence))
    , rt_(std::move(runtime))
    , rows_(std::make_shared<slint::VectorModel<SettingRow>>())
    , crumbs_(std::make_shared<slint::VectorModel<slint::SharedString>>())
    , cards_(std::make_shared<slint::VectorModel<CategoryCard>>())
    , problems_(std::make_shared<slint::VectorModel<::ConfigProblem>>())
    , keybinds_(std::make_unique<KeybindsController>(ui_, store_))
    , applied_(store_->config()) {}

void SettingsController::wire(MainWindow& ui) {
    ui.set_settings_rows(rows_);
    ui.set_settings_breadcrumbs(crumbs_);
    ui.set_settings_cards(cards_);
    ui.set_config_problems(problems_);
    ui.set_config_path(slint::SharedString(store_->path().string()));
    ui.set_about_build(slint::SharedString(build_string()));
    for (const FieldMeta& f : config_fields()) {
        if (std::string_view(f.section) == "interface" && std::string_view(f.key) == "dark_theme") {
            ui.set_dark_theme_field_id(f.id);
        } else if (std::string_view(f.section) == "interface" && std::string_view(f.key) == "light_theme") {
            ui.set_light_theme_field_id(f.id);
        }
    }
    rebuild_problems();
    keybinds_->install(ui);

    std::weak_ptr<SettingsController> weak = weak_from_this();
    auto with = [weak](auto fn) {
        return [weak, fn](auto&&... args) {
            if (auto self = weak.lock()) fn(*self, std::forward<decltype(args)>(args)...);
        };
    };

    ui.on_settings_opened(with([](SettingsController& s, SettingsCategory c) { s.open(enum_cast<SettingsPage>(c)); }));
    ui.on_settings_closed(with([](SettingsController& s) { s.close(); }));
    ui.on_settings_category_selected(with([](SettingsController& s, SettingsCategory c) {
        s.set_search({});
        s.navigate(enum_cast<SettingsPage>(c));
    }));
    ui.on_settings_breadcrumb_clicked(with([](SettingsController& s, int index) {
        if (index == 0) {
            s.clear_search_ui();
            s.set_search({});
            s.navigate(SettingsPage::Overview);
        } else if (index == 1 && s.page_ != SettingsPage::Overview) {
            // Up to the category: clears a Keybinds filter or scroll-spy group and scrolls to
            // the top (§3.5.4).
            s.clear_search_ui();
            s.set_search({});
            s.navigate(s.page_);
        }
    }));
    ui.on_settings_search_changed(with([](SettingsController& s, slint::SharedString q) { s.set_search(std::string(q)); }));
    ui.on_setting_bool_changed(with([](SettingsController& s, int id, bool v) {
        (void)s.store_->set(static_cast<FieldId>(id), v);
    }));
    ui.on_setting_number_changed(with([](SettingsController& s, int id, float v) {
        (void)s.store_->set(static_cast<FieldId>(id), static_cast<double>(v));
    }));
    ui.on_setting_choice_changed(with([](SettingsController& s, int id, int index) {
        if (index >= 0) (void)s.store_->set(static_cast<FieldId>(id), static_cast<std::size_t>(index));
    }));
    ui.on_setting_text_committed(with([](SettingsController& s, int id, slint::SharedString text) {
        s.on_text_committed(static_cast<FieldId>(id), std::string_view(text));
    }));
    ui.on_setting_reset(with([](SettingsController& s, int id) {
        s.errors_.erase(static_cast<FieldId>(id));
        s.store_->reset(static_cast<FieldId>(id));
        s.update_row(static_cast<FieldId>(id));
    }));
    ui.on_setting_action(with([](SettingsController& s, int id) { s.on_action(static_cast<FieldId>(id)); }));
    ui.on_setting_item_action(with([](SettingsController& s, int id, slint::SharedString verb, int index) {
        s.on_item_action(static_cast<FieldId>(id), std::string_view(verb), index);
    }));
    ui.on_setting_reveal(with([](SettingsController& s, int id) {
        if (id < 0 || static_cast<std::size_t>(id) >= config_fields().size()) return;
        const auto page = page_of(config_fields()[static_cast<std::size_t>(id)].category);
        if (!page) return;
        if (auto locked_ui = s.ui_.lock()) (*locked_ui)->set_settings_search_query("");
        s.set_search({});
        s.navigate(*page);
        s.flash(static_cast<FieldId>(id));
    }));
    ui.on_settings_command(with([](SettingsController& s, slint::SharedString c) { s.on_command(std::string_view(c)); }));
    ui.on_toast_action_clicked(with([](SettingsController& s) { s.on_toast_action(); }));

    // --- Keybinds (§3.5, §4.5) ---
    ui.on_settings_group_scrolled(with([](SettingsController& s, slint::SharedString g) {
        if (s.page_ != SettingsPage::Keybinds || !s.search_.empty() || s.group_ == std::string_view(g)) return;
        s.group_ = std::string(g);
        s.rebuild_breadcrumbs();
    }));
    ui.on_settings_capture_requested(with([](SettingsController& s, int action) {
        if (action >= 0 && static_cast<std::size_t>(action) < kActionCount) s.open_for_capture(static_cast<Action>(action));
    }));
    ui.on_keybind_capture_started(with([](SettingsController& s, int action, int slot) {
        if (action >= 0 && action < s.keybinds_->row_count()) s.keybinds_->start_capture(action, slot);
    }));
    ui.on_keybind_capture_input([weak](const KeyInput& in) {
        auto s = weak.lock();
        return s && s->keybinds_->capture_input(in);
    });
    ui.on_keybind_capture_cancelled(with([](SettingsController& s) { s.keybinds_->cancel_capture(); }));
    ui.on_keybind_conflict_resolved(with([](SettingsController& s, bool replace) { s.keybinds_->resolve_conflict(replace); }));
    ui.on_keybind_removed(with([](SettingsController& s, int action, int slot) {
        if (action >= 0 && action < s.keybinds_->row_count()) s.keybinds_->remove(action, slot);
    }));
    ui.on_keybind_reset(with([](SettingsController& s, int action) {
        if (action >= 0 && action < s.keybinds_->row_count()) s.keybinds_->reset(action);
    }));
    ui.on_keybinds_reset_all(with([](SettingsController& s) { s.reset_all_keybinds(); }));
    // "Search by pressing a key" (§3.5.5): the next chord filters the list to its action(s).
    ui.on_keybind_key_search_input([weak](const KeyInput& in) {
        auto s = weak.lock();
        if (!s) return false;
        const auto chord = normalize_key(std::string_view(in.text), in.ctrl, in.alt, in.shift, in.meta);
        if (!chord) return true;  // modifiers alone: keep waiting
        const std::string text = format_chord(*chord);
        if (auto locked_ui = s->ui_.lock()) {
            (*locked_ui)->set_settings_key_search_active(false);
            (*locked_ui)->set_settings_search_query(slint::SharedString(text));
        }
        s->search_ = text;
        s->group_.clear();
        s->keybinds_->set_key_filter(*chord);
        s->rebuild_breadcrumbs();
        return true;
    });

    store_->on_changed = [weak](FieldId id) {
        if (auto self = weak.lock()) self->on_field_changed(id);
    };
    store_->on_replaced = [weak]() {
        auto self = weak.lock();
        if (!self) return;
        self->refresh_all();
        if (self->rt_.config_replaced) self->rt_.config_replaced();
    };
}

// --- Navigation -------------------------------------------------------------------------------

void SettingsController::open(SettingsPage page) {
    auto ui = ui_.lock();
    if (!ui) return;
    (*ui)->set_active_popover(ActivePopover::None);
    search_.clear();
    (*ui)->set_settings_search_query("");
    if (!(*ui)->get_settings_open()) {
        if (rt_.set_video_handoff_paused) rt_.set_video_handoff_paused(true);
        (*ui)->set_settings_open(true);
    }
    navigate(page);
}

void SettingsController::close() {
    auto ui = ui_.lock();
    if (!ui || !(*ui)->get_settings_open()) return;
    keybinds_->cancel_capture();
    search_.clear();
    group_.clear();
    (*ui)->set_settings_search_query("");
    (*ui)->set_settings_key_search_active(false);
    (*ui)->set_settings_open(false);
    if (rt_.set_video_handoff_paused) rt_.set_video_handoff_paused(false);
}

void SettingsController::navigate(SettingsPage page) {
    keybinds_->cancel_capture();
    page_ = page;
    group_.clear();
    keybinds_->set_text_filter(page == SettingsPage::Keybinds ? search_ : std::string());
    if (auto ui = ui_.lock()) {
        (*ui)->set_settings_category(enum_cast<SettingsCategory>(page));
        if (page != SettingsPage::Keybinds) (*ui)->set_settings_key_search_active(false);
        (*ui)->set_keybind_scroll_row(-1);
        (*ui)->set_settings_scroll_serial(++scroll_serial_);  // content scroll resets (§3.3)
    }
    if (page == SettingsPage::Library && rt_.query_thumbnail_cache_size) {
        rt_.query_thumbnail_cache_size([weak = weak_from_this()](uint64_t bytes) {
            if (auto self = weak.lock()) {
                self->cache_size_text_ = format_bytes(bytes);
                if (auto id = find_config_field("library", "clear_thumbnail_cache")) self->update_row(*id);
            }
        });
    }
    if (page == SettingsPage::Plugins && rt_.plugins_opened) rt_.plugins_opened();
    rebuild_rows();
    rebuild_breadcrumbs();
    if (page == SettingsPage::Overview) rebuild_cards();
}

void SettingsController::set_search(std::string query) {
    if (query == search_) return;
    search_ = std::move(query);
    group_.clear();
    // On Keybinds the search filters the keybind list (§3.5.5); elsewhere it searches settings.
    if (page_ == SettingsPage::Keybinds) keybinds_->set_text_filter(search_);
    rebuild_rows();
    rebuild_breadcrumbs();
}

// --- Models -----------------------------------------------------------------------------------

std::string SettingsController::folder_display(const std::filesystem::path& p, bool mark_default) const {
    std::filesystem::path shown = p;
    if (shown.empty() && rt_.default_library_root) shown = rt_.default_library_root();
    std::string s = shown.string();
    if (const char* home = std::getenv("HOME"); home && *home) {
        const std::string_view h(home);
        if (s.starts_with(h) && (s.size() == h.size() || s[h.size()] == '/')) s = "~" + s.substr(h.size());
    }
    // Middle-elide long paths by component: ~/Videos/…/Anime
    if (s.size() > 40) {
        std::vector<std::string> parts;
        for (auto part : std::views::split(s, '/')) parts.emplace_back(part.begin(), part.end());
        if (parts.size() > 3) s = parts[0] + "/" + parts[1] + "/…/" + parts.back();
    }
    if (p.empty() && mark_default) s += "  (default)";
    return s;
}

SettingRow SettingsController::make_row(FieldId id) const {
    const FieldMeta& f = config_fields()[id];
    const Config& cfg = store_->config();
    SettingRow r{};
    r.id = id;
    r.kind = enum_cast<::SettingKind>(f.kind);
    r.label = slint::SharedString(f.label);
    r.help = slint::SharedString(f.help);
    r.category = enum_cast<SettingsCategory>(page_of(f.category).value_or(SettingsPage::General));
    r.category_label = slint::SharedString(f.section_label);
    r.min = static_cast<float>(f.min);
    r.max = static_cast<float>(f.max);
    r.step = static_cast<float>(f.step);
    r.unit = slint::SharedString(f.unit);
    r.danger = f.danger;
    r.choice_index = -1;
    const FieldValue v = get_field(cfg, id);
    switch (f.kind) {
        case SettingKind::Toggle:
            r.bool_value = std::get<bool>(v);
            break;
        case SettingKind::Segmented:
        case SettingKind::Dropdown: {
            std::vector<slint::SharedString> choices;
            for (const char* label : f.choice_labels) choices.emplace_back(label);
            r.choices = std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(choices));
            r.choice_index = static_cast<int>(std::get<std::size_t>(v));
            break;
        }
        case SettingKind::Slider:
            r.number_value = static_cast<float>(std::get<double>(v));
            break;
        case SettingKind::LanguageList:
        case SettingKind::Folder:
        case SettingKind::Button:
        case SettingKind::Text:
        case SettingKind::RootList:
            break;
    }
    if (!r.choices) r.choices = std::make_shared<slint::VectorModel<slint::SharedString>>();
    r.placeholder = slint::SharedString(f.placeholder);
    r.group = slint::SharedString(f.group);
    std::vector<RootItem> items;

    if (f.kind == SettingKind::Folder) {
        const std::string& p = std::get<std::string>(v);
        const std::string fallback = std::string_view(f.key) == "staging_dir" ? "Cache folder" : "Found automatically";
        r.value_text = slint::SharedString(p.empty() ? fallback + "  (default)" : folder_display(p, false));
        r.default_text = slint::SharedString(fallback);
    } else if (f.kind == SettingKind::RootList) {
        const auto& roots = std::get<std::vector<std::string>>(v);
        for (const std::string& uri : roots) items.push_back(root_item(uri));
        if (roots.empty()) {
            // The implicit default is shown as a row too, so the list never looks empty.
            RootItem d = root_item(rt_.default_library_root ? rt_.default_library_root().string() : std::string());
            d.detail = slint::SharedString(std::string(d.detail) + "  (default)");
            items.push_back(d);
        }
        r.value_text = slint::SharedString(format_field_value(cfg, id));
        r.default_text = "System Videos folder";
        r.secondary_text = rt_.pick_drive_folder && (!rt_.drive_folder_available || rt_.drive_folder_available())
                               ? "Add Google Drive folder…"
                               : "";
    } else if (f.kind == SettingKind::LanguageList) {
        const auto& list = std::get<std::vector<std::string>>(v);
        std::string joined;
        for (std::size_t i = 0; i < list.size(); ++i) joined += (i ? ", " : "") + list[i];
        r.value_text = slint::SharedString(joined);
        r.default_text = "none";
    } else if (f.kind == SettingKind::Button) {
        const std::string_view key = f.key;
        if (key == "clear_thumbnail_cache") {
            r.value_text = slint::SharedString(cache_size_text_.empty() ? std::string("Clear cache")
                                                                        : std::format("Clear cache ({})", cache_size_text_));
        } else if (key == "prune_missing_watch_history") {
            r.value_text = "Prune missing";
        } else {
            r.value_text = slint::SharedString(std::string(f.label) == "Clear watch history" ? "Clear history…" : "Clear…");
        }
        r.default_text = "Clear";  // confirm text for the two-step button
    } else {
        r.value_text = slint::SharedString(format_field_value(cfg, id));
        r.default_text = slint::SharedString(format_field_value(default_config(), id));
    }
    r.items = std::make_shared<slint::VectorModel<RootItem>>(std::move(items));
    r.modified = f.kind != SettingKind::Button && !field_is_default(cfg, id);
    if (auto it = errors_.find(id); it != errors_.end()) r.error = slint::SharedString(it->second);
    return r;
}

RootItem SettingsController::root_item(const std::string& uri) const {
    RootItem item{};
    item.uri = slint::SharedString(uri);
    // First, because a plugin may also be the one that opens gdrive:// (docs/plugin-system-spec.md §13).
    if (const auto known = rt_.describe_plugin_root ? rt_.describe_plugin_root(uri) : std::nullopt) {
        item.cloud = true;
        item.missing = !known->usable;
        item.name = slint::SharedString(known->name);
        item.detail = slint::SharedString(known->detail);
        return item;
    }
    if (is_gdrive_uri(uri)) {
        item.cloud = true;
        auto [name, detail] = rt_.describe_drive_root ? rt_.describe_drive_root(uri)
                                                      : std::pair<std::string, std::string>{"Google Drive folder", ""};
        item.name = slint::SharedString(name);
        item.detail = slint::SharedString(detail);
        item.missing = !rt_.describe_drive_root;  // not scannable in a build without cloud support
        return item;
    }
    if (is_remote_uri(uri) || is_unclaimed_remote_uri(uri)) {
        // Only the folder's plugin knows more about it (docs/plugin-system-spec.md §12.3).
        const std::string scheme = uri.substr(0, uri.find(':'));
        item.cloud = true;
        item.missing = true;
        item.name = slint::SharedString(uri);
        item.detail = slint::SharedString(std::format("Needs a plugin that opens {}:// folders", scheme));
        return item;
    }
    const std::filesystem::path p(uri);
    item.name = slint::SharedString(p.filename().empty() ? uri : p.filename().string());
    item.detail = slint::SharedString(folder_display(p, /*mark_default=*/false));
    std::error_code ec;
    // content:// roots (Android) can't be checked here; the library reports them if they're gone.
    item.missing = !uri.empty() && !uri.contains("://") && !std::filesystem::is_directory(p, ec);
    return item;
}

void SettingsController::rebuild_rows() {
    std::vector<SettingRow> rows;
    if (page_ == SettingsPage::Keybinds) {
        // The Keybinds page has its own model (keybind-rows).
    } else if (!search_.empty()) {
        const std::string q = lower(search_);
        for (const FieldMeta& f : config_fields()) {
            if (f.category == Category::Plugins && !rt_.plugins_summary) continue;  // built without plugins
            if (contains_ci(f.label, q) || contains_ci(f.help, q) || contains_ci(f.section_label, q) ||
                contains_ci(f.key, q)) {
                rows.push_back(make_row(f.id));
            }
        }
    } else if (is_field_page(page_)) {
        // Group headings (§8.2): only the first row of each group carries its name.
        std::string_view last_group;
        for (const FieldMeta& f : config_fields()) {
            if (page_of(f.category) != page_) continue;
            // dark_theme and light_theme are rendered by the visual ThemePicker on General
            // (still included in Settings search results and Overview summaries).
            if (page_ == SettingsPage::General && std::string_view(f.section) == "interface" &&
                (std::string_view(f.key) == "dark_theme" || std::string_view(f.key) == "light_theme")) {
                continue;
            }
            SettingRow r = make_row(f.id);
            if (std::string_view(f.group) == last_group) r.group = "";
            last_group = f.group;
            rows.push_back(std::move(r));
        }
    }
    if (!search_.empty()) {
        for (auto& r : rows) r.group = "";
    }
    rows_->set_vector(std::move(rows));
}

void SettingsController::rebuild_breadcrumbs() {
    std::vector<slint::SharedString> crumbs{"Settings"};
    if (page_ == SettingsPage::Keybinds) {
        crumbs.emplace_back("Keybinds");
        if (!search_.empty()) {
            crumbs.emplace_back(std::format("Search \"{}\"", search_));
        } else if (!group_.empty()) {
            crumbs.emplace_back(group_);  // scroll-spy: Settings › Keybinds › Seeking
        }
    } else if (!search_.empty()) {
        crumbs.emplace_back(std::format("Search \"{}\"", search_));
    } else if (page_ != SettingsPage::Overview) {
        crumbs.emplace_back(page_label(page_));
    }
    std::string label;
    for (std::size_t i = 0; i < crumbs.size(); ++i) label += (i ? ", " : "") + std::string(crumbs[i]);
    crumbs_->set_vector(std::move(crumbs));
    if (auto ui = ui_.lock()) (*ui)->set_settings_location_label(slint::SharedString(label));
}

void SettingsController::rebuild_cards() {
    const Config& cfg = store_->config();
    std::vector<CategoryCard> cards;
    for (SettingsPage page : kFieldPages) {
        std::string summary;
        int changed = 0;
        int shown = 0;
        if (page == SettingsPage::Cloud && rt_.cloud_summary) {
            summary = rt_.cloud_summary();
            shown = 3;
        }
        for (const FieldMeta& f : config_fields()) {
            if (page_of(f.category) != page || f.kind == SettingKind::Button) continue;
            if (!field_is_default(cfg, f.id)) ++changed;
            if (shown < 3) {
                std::string v = format_field_value(cfg, f.id);
                if (f.kind == SettingKind::Folder) v = folder_display(v);
                if (f.kind == SettingKind::RootList) {
                    const auto& roots = cfg.library.roots;
                    v = roots.empty() ? folder_display({})
                        : roots.size() == 1 ? folder_display(roots.front(), false)
                                            : std::format("{} folders", roots.size());
                }
                if (f.kind == SettingKind::LanguageList && v.empty()) v = "any language";
                if (f.kind == SettingKind::Toggle) v = std::format("{} {}", lower(f.label), v == "On" ? "on" : "off");
                summary += (shown ? " · " : "") + v;
                ++shown;
            }
        }
        cards.push_back({enum_cast<SettingsCategory>(page), slint::SharedString(page_label(page)),
                         slint::SharedString(summary), changed});
        if (page == SettingsPage::Cloud && rt_.plugins_summary) {
            const auto differs = std::ranges::count_if(config_fields(), [&](const FieldMeta& f) {
                return f.category == Category::Plugins && !field_is_default(cfg, f.id);
            });
            cards.push_back({SettingsCategory::Plugins, "Plugins", slint::SharedString(rt_.plugins_summary()), static_cast<int>(differs)});
        }
    }
    int keybinds_changed = 0;
    const Keymap& defaults = Keymap::defaults();
    for (const ActionMeta& m : kActions) keybinds_changed += cfg.keybinds[m.action] != defaults[m.action];
    cards.push_back({SettingsCategory::Keybinds, "Keybinds",
                     keybinds_changed ? slint::SharedString(std::format("{} custom shortcut{}", keybinds_changed,
                                                                        keybinds_changed == 1 ? "" : "s"))
                                      : slint::SharedString("Default shortcuts"),
                     keybinds_changed});
    const auto problems = count_errors_or_warnings(store_->problems());
    cards.push_back({SettingsCategory::About, "About",
                     problems ? slint::SharedString(std::format("config.toml: {} problem{}", problems, problems == 1 ? "" : "s"))
                              : slint::SharedString("Version, configuration file"),
                     0});
    cards_->set_vector(std::move(cards));
}

void SettingsController::rebuild_problems() {
    std::vector<::ConfigProblem> out;
    for (const auto& p : store_->problems()) {
        if (p.severity == Severity::Info) continue;
        out.push_back({static_cast<int>(p.line), static_cast<int>(p.column), slint::SharedString(p.key),
                       slint::SharedString(p.message), slint::SharedString(severity_name(p.severity))});
    }
    problems_->set_vector(std::move(out));
    if (auto ui = ui_.lock()) {
        (*ui)->set_config_problem_count(static_cast<int>(count_errors_or_warnings(store_->problems())));
        (*ui)->set_config_readonly_reason(slint::SharedString(store_->mode().read_only ? store_->mode().reason : ""));
    }
}

void SettingsController::update_row(FieldId id) {
    for (std::size_t i = 0; i < rows_->row_count(); ++i) {
        if (auto r = rows_->row_data(i); r && r->id == id) {
            SettingRow next = make_row(id);
            next.group = r->group;  // only a group's first row shows its heading
            rows_->set_row_data(i, next);
        }
    }
}

void SettingsController::refresh_all() {
    rebuild_rows();
    rebuild_breadcrumbs();
    rebuild_cards();
    rebuild_problems();
}

void SettingsController::flash(FieldId id) {
    if (auto ui = ui_.lock()) {
        (*ui)->set_settings_flash_id(id);
        (*ui)->set_settings_flash_serial(++flash_serial_);
    }
}

// --- Changes ----------------------------------------------------------------------------------

void SettingsController::on_field_changed(FieldId id) {
    auto ui = ui_.lock();
    const Config& cur = store_->config();
    if (ui) apply(id, applied_, cur, **ui);
    // Track what has been applied field by field: replace() and reload() notify one field at a
    // time, and each apply() compares against that field's previously applied value.
    if (config_fields()[id].kind != SettingKind::Button) (void)set_field(applied_, id, get_field(cur, id));
    update_row(id);
    if (page_ == SettingsPage::Overview) rebuild_cards();
    // The undo snapshot is discarded on the next change (§10).
    if (!applying_undo_ && undo_) discard_undo();
}

void SettingsController::library_roots_described() {
    if (const auto id = find_config_field("library", "roots")) update_row(*id);
}

void SettingsController::on_keymap_changed() {
    keybinds_->on_keymap_changed();
    if (page_ == SettingsPage::Overview) rebuild_cards();
    if (!applying_undo_ && undo_) discard_undo();
}

void SettingsController::discard_undo() {
    undo_.reset();
    dismiss_toast(ToastKind::UndoSettings);
    dismiss_toast(ToastKind::UndoKeybinds);
}

void SettingsController::clear_search_ui() {
    if (auto ui = ui_.lock()) {
        (*ui)->set_settings_search_query("");
        (*ui)->set_settings_key_search_active(false);
    }
}

void SettingsController::open_for_capture(Action action) {
    open(SettingsPage::Keybinds);
    if (auto ui = ui_.lock()) {
        (*ui)->set_keybind_scroll_row(keybinds_->row_index(action));
        (*ui)->set_keybind_scroll_row_serial(++scroll_row_serial_);
    }
    keybinds_->start_capture(static_cast<int>(std::to_underlying(action)), 0);
}

void SettingsController::apply(FieldId id, const Config& prev, const Config& cur, MainWindow& ui) {
    const FieldMeta& f = config_fields()[id];
    const std::string_view sec = f.section;
    const std::string_view key = f.key;
    auto mpv = [&](std::string_view name, std::string value) {
        if (rt_.set_mpv_property) rt_.set_mpv_property(name, std::move(value));
    };

    if (sec == "interface" || (sec == "playback" && (key == "seek_step_s" || key == "volume_step" ||
                                                     key == "autoplay_delay"))) {
        apply_preferences(ui, cur);
        return;
    }
    if (sec == "playback" && key == "background_audio") {
        if (rt_.background_audio_changed && prev.playback.background_audio != cur.playback.background_audio) {
            rt_.background_audio_changed(cur.playback.background_audio);
        }
        return;
    }
    if (sec == "playback" && key == "autoplay") {
        apply_preferences(ui, cur);
        if (rt_.autoplay_changed && prev.playback.autoplay != cur.playback.autoplay) {
            rt_.autoplay_changed(cur.playback.autoplay);
        }
        return;
    }
    if (sec == "playback" && key == "volume_max") {
        apply_preferences(ui, cur);
        const float max = cur.playback.volume_max == VolumeMax::Boost ? 150.0f : 100.0f;
        mpv("volume-max", std::format("{}", max));
        if (ui.get_volume() > max) ui.invoke_volume_changed(max);
        return;
    }
    // Session values follow a new default only if the user has not changed them in the Quick
    // Settings popover (§3.7): the popover's value still equals the old default.
    if (sec == "playback" && key == "speed") {
        if (std::abs(ui.get_playback_speed() - static_cast<float>(prev.playback.speed)) < 0.001f) {
            const auto s = static_cast<float>(cur.playback.speed);
            ui.set_playback_speed(s);
            ui.invoke_speed_changed(s);
        }
        return;
    }
    if (sec == "playback" && key == "loop_mode") {
        if (ui.get_loop_mode() == enum_cast<::LoopMode>(prev.playback.loop_mode) && rt_.set_loop_mode) {
            rt_.set_loop_mode(cur.playback.loop_mode);
        }
        return;
    }
    if (sec == "video" && key == "hwdec") {
        if (std::string_view(ui.get_hwdec_mode()) == enum_name(prev.video.hwdec)) {
            const slint::SharedString mode(enum_name(cur.video.hwdec));
            ui.set_hwdec_mode(mode);
            ui.invoke_hwdec_changed(mode);
        }
        return;
    }
    if (sec == "video" && key == "aspect") {
        if (std::string_view(ui.get_aspect_ratio()) == enum_name(prev.video.aspect)) {
            const slint::SharedString aspect(enum_name(cur.video.aspect));
            ui.set_aspect_ratio(aspect);
            ui.invoke_aspect_changed(aspect);
        }
        return;
    }
    if (sec == "mini" && key == "fps_cap") {
        if (ui.get_mini_fps_cap() == (prev.mini.fps_cap == FpsCap::Fps30)) {
            const bool cap = cur.mini.fps_cap == FpsCap::Fps30;
            ui.set_mini_fps_cap(cap);
            ui.invoke_mini_fps_cap_changed(cap);
        }
        return;
    }
    if (sec == "mini" && key == "corner") {
        ui.set_mini_corner(enum_cast<::MiniCorner>(cur.mini.corner));
        return;
    }
    if (sec == "audio" && key == "languages") {
        mpv("alang", join_languages(cur.audio.languages));
        return;
    }
    if (sec == "subtitles") {
        if (key == "languages") mpv("slang", join_languages(cur.subtitles.languages));
        if (key == "visible") mpv("sub-visibility", cur.subtitles.visible ? "yes" : "no");
        if (key == "auto_load") mpv("sub-auto", std::string(enum_name(cur.subtitles.auto_load)));
        return;
    }
    if (sec == "library" && key == "roots") {
        if (rt_.set_library_roots) rt_.set_library_roots(cur.library.roots);
        return;
    }
    if (sec == "cloud") {
        if (rt_.set_cloud_config) rt_.set_cloud_config(cur.cloud);
        if (key == "ytdlp_path" && rt_.browser_changed) rt_.browser_changed();
        return;
    }
    if (sec == "browser_sign_in") {
        if (rt_.browser_changed) rt_.browser_changed();
        return;
    }
    if (sec == "playback" && (key == "resume" || key == "resume_rewind_s" || key == "resume_start_pct" ||
                              key == "resume_start_cap_s" || key == "watched_end_pct" || key == "watched_end_cap_s")) {
        if (rt_.set_watch_history_config) rt_.set_watch_history_config(watch_history_config(cur));
        return;
    }
    if (sec == "library" && key == "thumbnails") {
        if (rt_.set_thumbnails_enabled) rt_.set_thumbnails_enabled(cur.library.thumbnails);
        return;
    }
    if (sec == "library" && (key == "record_watch_history" || key == "capture_playback_frames" ||
                             key == "max_history_entries" || key == "history_flush_interval_s")) {
        if (rt_.set_watch_history_config) rt_.set_watch_history_config(watch_history_config(cur));
        return;
    }
}

void SettingsController::on_text_committed(FieldId id, std::string_view text) {
    if (id >= config_fields().size()) return;
    const FieldMeta& f = config_fields()[id];
    FieldValue value;
    if (f.kind == SettingKind::LanguageList) {
        value = split_languages(text);
    } else {
        value = std::string(text);
    }
    const SetResult res = store_->set(id, value);
    if (res.status == SetStatus::Invalid) {
        errors_[id] = res.message;  // the previous value is kept (§3.6)
    } else {
        errors_.erase(id);
    }
    update_row(id);
}

void SettingsController::add_root(FieldId id, std::string uri) {
    auto roots = std::get<std::vector<std::string>>(get_field(store_->config(), id));
    if (auto parent = library_root_container(roots, uri)) {
        errors_[id] = std::format("Already included in {}", std::string(root_item(*parent).name));
        update_row(id);
        return;
    }
    if (roots.size() >= kMaxLibraryRoots) {
        errors_[id] = std::format("At most {} library folders.", kMaxLibraryRoots);
        update_row(id);
        return;
    }
    roots.push_back(std::move(uri));
    const SetResult res = store_->set(id, roots);
    if (res.status == SetStatus::Ok) {
        errors_.erase(id);
    } else {
        errors_[id] = res.message;
    }
    update_row(id);
}

void SettingsController::on_item_action(FieldId id, std::string_view verb, int index) {
    if (id >= config_fields().size() || config_fields()[id].kind != SettingKind::RootList) return;
    if (verb == "remove") {
        auto roots = std::get<std::vector<std::string>>(get_field(store_->config(), id));
        if (index < 0 || static_cast<std::size_t>(index) >= roots.size()) return;  // the implicit default row
        roots.erase(roots.begin() + index);
        errors_.erase(id);
        (void)store_->set(id, roots);
        update_row(id);
    } else if (verb == "add-secondary" && rt_.pick_drive_folder) {
        rt_.pick_drive_folder([weak = weak_from_this(), id](std::string uri) {
            auto self = weak.lock();
            if (!self || uri.empty()) return;
            self->add_root(id, std::move(uri));
        });
    }
}

void SettingsController::on_action(FieldId id) {
    if (id >= config_fields().size()) return;
    const FieldMeta& f = config_fields()[id];
    const std::string_view key = f.key;
    if (f.kind == SettingKind::RootList) {
        if (!rt_.pick_folder) return;
        rt_.pick_folder([weak = weak_from_this(), id](DialogResult result) {
            auto self = weak.lock();
            if (!self || result.status == DialogStatus::Cancelled) return;
            if (result.status == DialogStatus::Unavailable) {
                const std::string& hint = self->rt_.no_picker_hint;
                self->errors_[id] = std::format("{} Or add the folder to config.toml.",
                                                hint.empty() ? std::string("No folder picker is available.") : hint);
                self->update_row(id);
                return;
            }
            std::error_code ec;
            // Pickers on Android return content:// tree URIs, which only the platform can check.
            if (!result.path.contains("://") && !std::filesystem::is_directory(result.path, ec)) {
                self->errors_[id] = std::format("Not a folder: {}", result.path);
                self->update_row(id);
                return;
            }
            self->add_root(id, result.path);
        });
        return;
    }
    if (f.kind == SettingKind::Folder) {
        if (!rt_.pick_folder) return;
        rt_.pick_folder([weak = weak_from_this(), id](DialogResult result) {
            auto self = weak.lock();
            if (!self || result.status == DialogStatus::Cancelled) return;
            if (result.status == DialogStatus::Unavailable) {
                const std::string& hint = self->rt_.no_picker_hint;
                self->errors_[id] = std::format("{} Or set the folder in config.toml.",
                                                hint.empty() ? std::string("No folder picker is available.") : hint);
                self->update_row(id);
                return;
            }
            const std::string& chosen = result.path;
            std::error_code ec;
            if (!std::filesystem::is_directory(chosen, ec)) {
                self->errors_[id] = std::format("Not a folder: {}", chosen);
                self->update_row(id);
                return;
            }
            self->errors_.erase(id);
            (void)self->store_->set(id, chosen);
            self->update_row(id);
        });
        return;
    }
    if (key == "clear_thumbnail_cache") {
        if (rt_.clear_thumbnail_cache) rt_.clear_thumbnail_cache();
        cache_size_text_ = format_bytes(0);
        update_row(id);
    } else if (key == "prune_missing_watch_history") {
        if (rt_.prune_missing_watch_history) {
            rt_.prune_missing_watch_history([weak = weak_from_this()](std::size_t removed) {
                auto self = weak.lock();
                if (!self) return;
                if (removed == 0) {
                    self->show_toast("No missing entries found.", "", ToastKind::None);
                } else if (removed == 1) {
                    self->show_toast("Removed 1 missing entry from watch history.", "", ToastKind::None);
                } else {
                    self->show_toast(std::format("Removed {} missing entries from watch history.", removed),
                                     "", ToastKind::None);
                }
            });
        }
    } else if (key == "clear_watch_history") {
        if (rt_.clear_watch_history) rt_.clear_watch_history();
        show_toast("Watch history cleared.", "", ToastKind::None);
    }
}

void SettingsController::on_command(std::string_view command) {
    if (command == "open-file") {
        if (rt_.open_config_file) rt_.open_config_file(store_->path(), serialize_config(store_->config(), {}));
    } else if (command == "reload") {
        // Reload from disk with a pending debounce: the pending write is cancelled first; the
        // disk version wins, because the user asked for it (§10).
        if (persistence_) persistence_->cancel();
        errors_.clear();
        store_->reload(load_config(store_->path()));
        applied_ = store_->config();
        refresh_all();
        if (count_errors_or_warnings(store_->problems()) == 0) show_toast("Settings reloaded from disk.", "", ToastKind::None);
    } else if (command == "reset-all-settings") {
        reset_all_settings();
    } else if (command == "retry-gpu-renderer") {
        if (rt_.retry_gpu_renderer) rt_.retry_gpu_renderer();
        show_toast("The GPU renderer will be tried next time mpvx starts.", "", ToastKind::None);
    }
}

void SettingsController::reset_all_settings() {
    const Config snapshot = store_->config();
    Config next = default_config();
    next.keybinds = snapshot.keybinds;  // "Reset all settings" keeps keybinds
    if (next == snapshot) return;
    store_->replace(next);
    undo_ = snapshot;
    show_toast("Settings reset.", "Undo", ToastKind::UndoSettings);
}

void SettingsController::reset_all_keybinds() {
    const Config snapshot = store_->config();
    const auto commands = keybinds_->custom_commands();
    if (snapshot.keybinds == Keymap::defaults() && commands.empty()) return;
    keybinds_->cancel_capture();
    store_->set_keymap(Keymap::defaults());
    keybinds_->set_custom_commands({});
    undo_ = snapshot;
    undo_commands_ = commands;
    show_toast("Keybinds reset.", "Undo", ToastKind::UndoKeybinds);
}

void SettingsController::show_startup_problems() {
    const std::size_t n = count_errors_or_warnings(store_->problems());
    if (n == 0) return;
    show_toast(std::format("config.toml: {} problem{}, defaults used.", n, n == 1 ? "" : "s"), "Show",
               ToastKind::Problems);
}

void SettingsController::show_toast(std::string text, std::string action, ToastKind kind) {
    toast_ = kind;
    if (kind != ToastKind::Custom) toast_custom_action_ = nullptr;
    if (auto ui = ui_.lock()) {
        if (kind != ToastKind::Custom) (*ui)->set_toast_duration_ms(0);
        (*ui)->set_toast_text(slint::SharedString(text));
        (*ui)->set_toast_action(slint::SharedString(action));
        (*ui)->set_toast_serial(++toast_serial_);
    }
}

void SettingsController::show_action_toast(std::string text, std::string action, std::function<void()> on_action,
                                           std::chrono::milliseconds duration) {
    toast_custom_action_ = std::move(on_action);
    if (auto ui = ui_.lock()) (*ui)->set_toast_duration_ms(static_cast<int>(duration.count()));
    show_toast(std::move(text), std::move(action), ToastKind::Custom);
}

void SettingsController::show_notice(std::string text) { show_toast(std::move(text), "", ToastKind::None); }

void SettingsController::dismiss_toast(ToastKind kind) {
    if (toast_ != kind) return;
    toast_ = ToastKind::None;
    if (auto ui = ui_.lock()) (*ui)->set_toast_text("");
}

void SettingsController::on_toast_action() {
    const ToastKind kind = std::exchange(toast_, ToastKind::None);
    switch (kind) {
        case ToastKind::Problems:
            if (auto ui = ui_.lock()) (*ui)->set_config_problems_expanded(true);
            open(SettingsPage::About);
            break;
        case ToastKind::UndoSettings:
        case ToastKind::UndoKeybinds:
            if (undo_) {
                applying_undo_ = true;
                store_->replace(*undo_);
                if (kind == ToastKind::UndoKeybinds) keybinds_->set_custom_commands(undo_commands_);
                applying_undo_ = false;
                undo_.reset();
            }
            break;
        case ToastKind::Custom:
            if (auto fn = std::exchange(toast_custom_action_, nullptr)) fn();
            break;
        case ToastKind::None:
            break;
    }
}

} // namespace mpvx::app
