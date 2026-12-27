#include "app/plugin_controller.hpp"

#include "app/plugin_rows.hpp"
#include "snap.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <ranges>
#include <utility>
#include <vector>

namespace mpvx::app {

using plugin::PluginOrigin;
using plugin::PluginState;
using plugin::PluginView;

std::string plugin_status(const PluginView& view) {
    if (view.state == PluginState::Stopping) return "Stopping…";
    if (!view.enabled) return "Off";
    switch (view.state) {
        case PluginState::Stopped: return "Starts when needed";
        case PluginState::Starting:
        case PluginState::Ready: return view.isolated ? "Running" : "Running · Not isolated";
        case PluginState::Backoff: return "Restarting…";
        case PluginState::Failed: return "Stopped after repeated errors";
        case PluginState::Blocked: return "Can't run";
        case PluginState::Stopping: break;
    }
    return {};
}

namespace {

using plugin::PluginSettingKind;

// "1.0.0 · by mpvx · github.com/owner/repo"
// The ID first: it is the only part that no other plugin can have.
std::string about(std::string_view id, std::string_view version, std::string_view author, std::string_view repo) {
    std::string out = std::format("{} · {}", id, version);
    if (!author.empty()) out += std::format(" · by {}", author);
    if (!repo.empty()) out += std::format(" · github.com/{}", repo);
    return out;
}

// 1234 → "1234", 12345 → "12.3k"
std::string compact(std::uint64_t n) {
    if (n < 10'000) return std::to_string(n);
    const bool millions = n >= 1'000'000;
    const std::uint64_t tenths = n / (millions ? 100'000 : 100);
    return std::format("{}.{}{}", tenths / 10, tenths % 10, millions ? "M" : "k");
}

RepositoryCard card_of(const plugin::RepositoryInfo& r) {
    RepositoryCard c{};
    c.name = shared(r.name);
    c.owner = shared(r.owner);
    c.initial = shared(r.owner.substr(0, 1));
    c.description = shared(r.description);
    c.language = shared(r.language);
    c.stars = shared(compact(r.stars));
    c.forks = shared(compact(r.forks));
    c.issues = shared(compact(r.issues));
    if (r.updated) {
        const std::chrono::year_month_day day{std::chrono::floor<std::chrono::days>(*r.updated)};
        c.updated = shared(std::format("Updated on {:%b} {}, {}", day.month(), static_cast<unsigned>(day.day()), static_cast<int>(day.year())));
    }
    if (!r.avatar.empty()) {
        c.avatar = slint::Image::load_from_path(shared(r.avatar.string()));
        c.has_avatar = c.avatar.size().width > 0;
    }
    return c;
}

std::vector<PluginPermission> permission_rows(const std::vector<plugin::PermissionLine>& lines) {
    std::vector<PluginPermission> out;
    for (const plugin::PermissionLine& l : lines) out.push_back({shared(l.text), l.emphasized, l.added});
    return out;
}

PluginRow row_of(const PluginView& view) {
    const bool problem = view.enabled && (view.state == PluginState::Failed || view.state == PluginState::Blocked);
    PluginRow r{};
    r.id = slint::SharedString(view.id);
    r.name = slint::SharedString(view.name);
    r.version = slint::SharedString(view.version);
    r.status = slint::SharedString(plugin_status(view));
    r.origin = view.origin == PluginOrigin::Development ? "Loaded for this run with --plugin-dev" : "";
    r.enabled = view.enabled;
    r.problem = problem;
    // Also why it isn't isolated, although it runs (§7.4).
    const bool explain = problem || (view.enabled && !view.isolated);
    r.message = slint::SharedString(explain ? view.message : "");
    r.commands = slint::SharedString(explain ? view.commands : "");
    r.update = shared(view.update);
    r.needs_approval = problem && view.reason == plugin::BlockReason::NotApproved;
    r.can_restart = !r.needs_approval && view.enabled && view.state != PluginState::Stopped && view.state != PluginState::Stopping;
    return r;
}

} // namespace

PluginController::PluginController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<plugin::PluginHost> host,
                                   std::shared_ptr<ConfigStore> store, Hooks hooks)
    : ui_(std::move(ui))
    , host_(std::move(host))
    , store_(std::move(store))
    , rows_(std::make_shared<slint::VectorModel<PluginRow>>())
    , notes_(std::make_shared<slint::VectorModel<slint::SharedString>>())
    , permissions_(std::make_shared<slint::VectorModel<PluginPermission>>())
    , settings_(std::make_shared<slint::VectorModel<SettingRow>>())
    , sites_(std::make_shared<slint::VectorModel<slint::SharedString>>())
    , available_(std::make_shared<slint::VectorModel<AvailablePlugin>>())
    , player_menu_(std::make_shared<slint::VectorModel<PluginMenuItem>>())
    , item_menu_(std::make_shared<slint::VectorModel<PluginMenuItem>>())
    , hooks_(std::move(hooks))
    , pages_([this](const std::string& id, const std::string& command, plugin::CommandContext context) { run_command(id, command, std::move(context)); }) {}

std::shared_ptr<PluginController> PluginController::install(const slint::ComponentHandle<MainWindow>& ui,
                                                            std::shared_ptr<plugin::PluginHost> host,
                                                            std::shared_ptr<ConfigStore> store, Hooks hooks) {
    std::shared_ptr<PluginController> self(
        new PluginController(slint::ComponentWeakHandle(ui), std::move(host), std::move(store), std::move(hooks)));
    self->wire(*ui);
    self->dialogs_ = PluginDialogs::install(ui, self->host_, self->hooks_.pick_file);
    // One update per turn of the event loop, however much a plugin writes to its log.
    self->host_->set_on_changed([weak = self->weak_from_this()] {
        const auto s = weak.lock();
        if (!s || s->refresh_posted_.exchange(true)) return;
        slint::invoke_from_event_loop([weak] {
            if (const auto c = weak.lock()) {
                c->refresh_posted_ = false;
                c->refresh();
            }
        });
    });
    self->refresh();
    return self;
}

void PluginController::detach() { host_->set_on_changed({}); }

void PluginController::wire(const MainWindow& ui) {
    const PluginUi& g = ui.global<PluginUi>();
    g.set_available(true);
    g.set_plugins(rows_);
    g.set_notes(notes_);
    g.set_store(available_);
    g.set_player_commands(player_menu_);
    g.set_item_commands(item_menu_);
    pages_.wire(g);
    const auto weak = weak_from_this();
    g.on_set_enabled([weak](const slint::SharedString& id, bool on) {
        if (const auto s = weak.lock()) s->set_enabled(id, on);
    });
    g.on_restart([weak](const slint::SharedString& id) {
        if (const auto s = weak.lock()) s->host_->restart(id);
    });
    g.on_show_log([weak](const slint::SharedString& id) {
        if (const auto s = weak.lock()) s->show_log(std::string(id));
    });
    const auto with = [weak](auto fn) {
        return [weak, fn](const auto&... args) {
            if (const auto s = weak.lock()) fn(*s, args...);
        };
    };
    using Self = PluginController;
    using Text = slint::SharedString;
    g.on_open_page(with([](Self& s, const Text& id) { s.open_page(std::string(id)); }));
    g.on_open_store(with([](Self& s) { s.open_store(); }));
    g.on_close_store(with([](Self& s) { s.close_store(); }));
    g.on_load_store(with([](Self& s) { s.host_->refresh_catalog(); }));
    g.on_select_plugin(with([](Self& s, int index) { s.select_plugin(index); }));
    g.on_load_repository(with([](Self& s) { s.load_repository(); }));
    g.on_open_repository(with([](Self& s) {
        if (!s.store_repo_.empty() && s.hooks_.open_url) s.hooks_.open_url("https://github.com/" + s.store_repo_);
    }));
    g.on_install(with([](Self& s, const Text& id) {
        s.begin(std::string(id));
        s.host_->install(id, s.answer_for(std::string(id)));
    }));
    g.on_install_from(with([](Self& s, const Text& repo) {
        std::string name(repo);
        // What people copy from the address bar.
        for (const std::string_view prefix : {"https://", "github.com/"}) {
            if (name.starts_with(prefix)) name.erase(0, prefix.size());
        }
        while (name.ends_with('/') || name.ends_with(' ')) name.pop_back();
        s.begin("");
        s.host_->install_unlisted(name, s.answer_for(""));
    }));
    g.on_review(with([](Self& s, const Text& id) {
        s.begin(std::string(id));
        s.host_->review(id, s.answer_for(std::string(id)));
    }));
    g.on_answer_consent(with([](Self& s, bool yes) { s.answer_consent(yes); }));
    g.on_remove(with([](Self& s, const Text& id, bool with_data) {
        s.host_->remove(id, with_data);
        if (with_data) s.forget_settings(std::string(id));
        s.page_id_.clear();
        s.refresh();
    }));
    g.on_allow_without_isolation(with([](Self& s, const Text& id, bool on) { s.host_->allow_without_isolation(id, on); }));
    g.on_forget_site(with([](Self& s, const Text& id, const Text& site) { s.host_->forget_site(id, site); }));
    g.on_open_homepage(with([](Self& s, const Text&) {
        if (s.page_ && !s.page_->homepage.empty() && s.hooks_.open_url) s.hooks_.open_url(s.page_->homepage);
    }));
    g.on_run_in_player(with([](Self& s, const Text& id, const Text& command) {
        const std::string path = s.hooks_.current_path ? s.hooks_.current_path() : std::string();
        s.run_command(std::string(id), std::string(command), {.source = "player", .path = path});
    }));
    g.on_run_on_item(with([](Self& s, const Text& id, const Text& command, const Text& path) {
        s.run_command(std::string(id), std::string(command), {.source = "item", .path = std::string(path)});
    }));
    g.on_setting_bool(with([](Self& s, int row, bool on) { s.change_setting(row, on); }));
    g.on_setting_number(with([](Self& s, int row, float value) {
        const auto* const v = s.setting(row);
        if (v) s.change_setting(row, schema::snap(static_cast<double>(value), v->setting.min, v->setting.max, v->setting.step));
    }));
    g.on_setting_choice(with([](Self& s, int row, int index) {
        const auto* const v = s.setting(row);
        if (v && index >= 0 && static_cast<std::size_t>(index) < v->setting.options.size()) {
            s.change_setting(row, v->setting.options[static_cast<std::size_t>(index)].value);
        }
    }));
    g.on_setting_text(with([](Self& s, int row, const Text& text) { s.change_setting(row, std::string(text)); }));
    g.on_setting_reset(with([](Self& s, int row) { s.change_setting(row, std::nullopt); }));
    g.on_setting_action(with([](Self& s, int row) { s.setting_action(row); }));
}

void PluginController::open_page(std::string id) {
    page_id_ = std::move(id);
    error_.clear();
    if (!page_id_.empty()) host_->page_opened(page_id_);
    refresh();
}

void PluginController::show(const std::string& id) {
    close_store();
    if (hooks_.open_settings) hooks_.open_settings();
    open_page(id);
}

void PluginController::install_plugin(const std::string& id) {
    show("");
    begin(id);
    host_->install(id, answer_for(id));
}

void PluginController::page_opened() {
    error_.clear();
    if (store_->config().plugins.check_updates) host_->refresh_catalog();
    refresh();
}

// --- The store --------------------------------------------------------------------------------

void PluginController::open_store() {
    const auto ui = ui_.lock();
    if (!ui) return;
    error_.clear();
    (*ui)->global<PluginUi>().set_store_open(true);
    if (store_->config().plugins.check_updates) host_->refresh_catalog();  // it may have failed when the page was opened
    refresh();
}

void PluginController::close_store() {
    store_id_.clear();
    show_repository({});
    if (const auto ui = ui_.lock()) (*ui)->global<PluginUi>().set_store_open(false);
    refresh();
}

// GitHub sees which plugins are looked at. So nothing is asked for one that arrow keys only pass, nor at all if the
// user doesn't want mpvx to ask by itself.
void PluginController::select_plugin(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= available_->row_count()) return;
    const std::string id(available_->row_data(static_cast<std::size_t>(index))->id);
    if (id == store_id_) return;
    store_id_ = id;
    refresh();
    RepositoryCard card{};
    if (store_->config().plugins.check_updates) {
        card.status = "Loading…";
        show_repository(card);
        repository_timer_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(300), [this] { load_repository(); });
    } else {
        card.asks = true;
        show_repository(card);
    }
}

void PluginController::load_repository() {
    if (store_repo_.empty()) return;
    RepositoryCard waiting{};
    waiting.status = "Loading…";
    show_repository(waiting);
    host_->repository_info(store_repo_, [weak = weak_from_this(), number = repository_asked_](plugin::Result<plugin::RepositoryInfo> r) {
        slint::invoke_from_event_loop([weak, number, r = std::move(r)] {
            const auto s = weak.lock();
            if (!s || number != s->repository_asked_) return;
            RepositoryCard card{};
            if (r) card = card_of(*r);
            else card.status = shared(r.error().user_message);
            s->show_repository(card);
        });
    });
}

// Also forgets what is still being asked.
void PluginController::show_repository(RepositoryCard card) {
    ++repository_asked_;
    repository_timer_.stop();
    if (const auto ui = ui_.lock()) (*ui)->global<PluginUi>().set_repository(card);
}

// --- Installing -------------------------------------------------------------------------------

void PluginController::begin(std::string busy) {
    error_.clear();
    busy_.insert(std::move(busy));
    refresh();
}

plugin::PluginHost::ConsentAnswer PluginController::answer_for(std::string busy) {
    return [weak = weak_from_this(), busy = std::move(busy)](plugin::Result<std::optional<plugin::Consent>> r) {
        slint::invoke_from_event_loop([weak, busy, r = std::move(r)]() mutable {
            const auto s = weak.lock();
            if (!s) return;
            s->busy_.erase(busy);
            if (!r) return s->fail_with(r.error().user_message);
            if (*r) return s->ask(std::move(**r));
            s->refresh();
        });
    };
}

// One after the other: a click that was meant for one plugin mustn't be the answer about another.
void PluginController::ask(plugin::Consent consent) {
    consents_.push_back(std::move(consent));
    if (consents_.size() == 1) show_consent();
    refresh();
}

void PluginController::show_consent() {
    const auto ui = ui_.lock();
    if (!ui) return;
    PluginConsent c{};
    if (!consents_.empty()) {
        const plugin::Consent& consent = consents_.front();
        permissions_->set_vector(permission_rows(consent.permissions));
        c.open = true;
        c.name = shared(consent.name);
        c.detail = shared(about(consent.id, consent.version, consent.author, consent.source));
        c.replaces = shared(consent.replaces);
        const auto views = host_->plugins();
        const auto it = std::ranges::find(views, consent.id, &PluginView::id);
        c.installed = consent.replaces.empty() && it != views.end();
        c.unlisted = consent.origin == PluginOrigin::Unlisted;
        c.old_list = consent.old_list;
        c.permissions = permissions_;
    }
    (*ui)->global<PluginUi>().set_consent(c);
}

void PluginController::answer_consent(bool yes) {
    if (consents_.empty()) return;
    const plugin::Consent c = std::move(consents_.front());
    consents_.pop_front();
    if (const auto ui = ui_.lock()) (*ui)->global<PluginUi>().set_consent({});  // also makes the next one a new dialog
    if (!consents_.empty()) {
        slint::invoke_from_event_loop([weak = weak_from_this()] {
            if (const auto s = weak.lock()) s->show_consent();
        });
    }
    if (!yes) return host_->discard(c.ticket);
    if (c.other_owner) forget_settings(c.id);
    if (c.replaces.empty()) {
        // Someone who installs it wants it on, whatever an earlier installation left in the config.
        const auto switches = store_->plugin_switches();
        const auto it = switches.find(c.id);
        const bool was_off = it != switches.end() && !it->second;
        if (was_off) store_->set_plugin_enabled(c.id, true);
        // The host may know the settings from when mpvx started only.
        const auto views = host_->plugins();
        const bool installed = std::ranges::contains(views, c.id, &PluginView::id);
        if (was_off || !installed) host_->set_enabled(c.id, true);
        if (!installed) host_->set_settings(c.id, store_->plugin_values()[c.id]);
    }
    host_->approve(c.ticket, [weak = weak_from_this()](const plugin::Result<void>& r) {
        slint::invoke_from_event_loop([weak, r] {
            const auto s = weak.lock();
            if (s && !r) s->fail_with(r.error().user_message);
        });
    });
}

void PluginController::fail_with(std::string text) {
    error_ = std::move(text);
    refresh();
    // Only the page shows it, and the user may have gone on to something else.
    const auto ui = ui_.lock();
    const bool shown = ui && (*ui)->get_settings_open() && (*ui)->get_settings_category() == ::SettingsCategory::Plugins;
    if (!shown && hooks_.notice) hooks_.notice(error_);
}

// What was chosen for a plugin with this ID that is gone.
void PluginController::forget_settings(const std::string& id) {
    const auto all = store_->plugin_values();
    const auto it = all.find(id);
    if (it == all.end()) return;
    for (const auto& [key, value] : it->second) store_->set_plugin_value(id, key, std::nullopt);
    host_->set_settings(id, {});
}

// --- A plugin's page --------------------------------------------------------------------------

const plugin::SettingView* PluginController::setting(int row) const {
    if (!page_ || row < 0 || static_cast<std::size_t>(row) >= page_->settings.size()) return nullptr;
    return &page_->settings[static_cast<std::size_t>(row)];
}

// nullopt: back to the default.
void PluginController::change_setting(int row, std::optional<ConfigStore::PluginValue> value) {
    const plugin::SettingView* const v = setting(row);
    if (!v) return;
    if (value == v->setting.fallback) value.reset();
    const std::string id = page_->id;
    store_->set_plugin_value(id, v->setting.key, value);
    auto all = store_->plugin_values();
    host_->set_settings(id, std::move(all[id]));
}

void PluginController::setting_action(int row) {
    const plugin::SettingView* const v = setting(row);
    if (!v) return;
    if (v->setting.kind == PluginSettingKind::Button) return run_command(page_->id, v->setting.command, {.source = "settings", .path = {}});
    const bool folder = v->setting.kind == PluginSettingKind::Folder;
    if ((!folder && v->setting.kind != PluginSettingKind::Executable) || !hooks_.pick) return;
    hooks_.pick(folder, [weak = weak_from_this(), id = page_->id, key = v->setting.key](const DialogResult& r) {
        const auto s = weak.lock();
        if (!s || r.status == DialogStatus::Cancelled) return;
        if (r.status == DialogStatus::Busy) return s->fail_with("Close the other file dialog first.");
        if (r.status == DialogStatus::Unavailable) return s->fail_with("No file picker is available. Set the path in config.toml.");
        s->store_->set_plugin_value(id, key, r.path);
        auto all = s->store_->plugin_values();
        s->host_->set_settings(id, std::move(all[id]));
    });
}

void PluginController::run_command(const std::string& id, const std::string& command, plugin::CommandContext context) {
    host_->run_command(id, command, std::move(context), [weak = weak_from_this()](const plugin::Result<void>& r) {
        if (r || r.error().user_message.empty()) return;  // the second: the user cancelled it
        slint::invoke_from_event_loop([weak, text = r.error().user_message] {
            const auto s = weak.lock();
            if (s && s->hooks_.notice) s->hooks_.notice(text);
        });
    });
}

void PluginController::set_enabled(std::string_view id, bool on) {
    const auto views = host_->plugins();
    const auto it = std::ranges::find(views, id, &PluginView::id);
    if (it == views.end()) return;
    // --plugin-dev lasts for this run and doesn't change the installed plugin's switch.
    if (it->origin != PluginOrigin::Development) store_->set_plugin_enabled(id, on);
    host_->set_enabled(id, on);
}

void PluginController::apply_config() {
    const auto switches = store_->plugin_switches();
    for (const PluginView& view : host_->plugins()) {
        if (view.origin == PluginOrigin::Development) continue;
        const auto it = switches.find(view.id);
        const bool on = it == switches.end() || it->second;
        if (on != view.enabled) host_->set_enabled(view.id, on);
    }
    const auto values = store_->plugin_values();
    for (const PluginView& view : host_->plugins()) {
        const auto it = values.find(view.id);
        host_->set_settings(view.id, it == values.end() ? plugin::PluginSettings{} : it->second);
    }
}

void PluginController::show_log(std::string id) {
    log_id_ = std::move(id);
    refresh();
}

void PluginController::refresh() {
    const auto views = host_->plugins();
    std::vector<PluginRow> rows;
    for (const PluginView& view : views) rows.push_back(row_of(view));
    for (PluginRow& r : rows) r.busy = busy_.contains(std::string(r.id));
    update_rows(*rows_, std::move(rows));

    std::vector<slint::SharedString> notes;
    for (const std::string& note : host_->notes()) notes.emplace_back(note);
    notes_->set_vector(std::move(notes));

    const auto ui = ui_.lock();
    if (!ui) return;
    const PluginUi& g = (*ui)->global<PluginUi>();
    const auto shown = std::ranges::find(views, log_id_, &PluginView::id);
    std::string text;
    if (shown != views.end()) {
        for (const std::string& line : host_->log(log_id_)) text += line + "\n";
        if (text.empty()) text = "Nothing yet.";
    }
    g.set_log_id(slint::SharedString(shown == views.end() ? "" : log_id_));
    g.set_log_name(slint::SharedString(shown == views.end() ? "" : shown->name));
    g.set_log(slint::SharedString(text));
    g.set_error(shared(error_));
    g.set_repo_busy(busy_.contains(""));
    refresh_details(**ui, views);
    refresh_store(**ui, views);
    refresh_commands(views);
    pages_.show_rail(g, views, page_id_);
    pages_.show_page(g, page_ ? &*page_ : nullptr);
    pages_.show_jobs(g, host_->jobs());
    dialogs_->refresh();
}

// --- Commands (docs/plugin-system-spec.md §10.4) ----------------------------------------------

void PluginController::refresh_commands(const std::vector<PluginView>& views) {
    std::vector<PluginMenuItem> player;
    std::vector<PluginMenuItem> item;
    std::vector<CommandKey> keys;
    for (const PluginView& v : views) {
        if (!v.enabled) continue;
        for (const plugin::PluginCommand& c : v.actions) {
            const auto in = [&](std::string_view context) { return std::ranges::any_of(c.contexts, [&](const std::string& x) { return x == context; }); };
            const PluginMenuItem row{shared(v.id), shared(c.id), shared(c.label)};
            if (in("player")) player.push_back(row);
            if (in("item")) item.push_back(row);
            if (!in("player") && !in("item") && !in("global")) continue;  // one for links only needs a link
            CommandKey k;
            k.plugin_id = v.id;
            k.plugin = v.name;
            k.command = c.id;
            k.label = c.label;
            k.ctx = in("global") ? Ctx::Global : Ctx::Player;
            k.on_video = !in("global") && !in("player");
            if (const auto chord = parse_chord(c.shortcut)) k.defaults.push_back(*chord);
            keys.push_back(std::move(k));
        }
    }
    update_rows(*player_menu_, std::move(player));
    update_rows(*item_menu_, std::move(item));
    if (hooks_.commands_changed) hooks_.commands_changed(std::move(keys));
}

void PluginController::run_shortcut(const CommandKey& command) {
    const std::string path = hooks_.current_path && command.ctx == Ctx::Player ? hooks_.current_path() : std::string();
    if (command.on_video && path.empty()) return;
    run_command(command.plugin_id, command.command, {.source = command.ctx == Ctx::Global ? "global" : command.on_video ? "item" : "player", .path = path});
}

bool PluginController::open_link(const std::string& url) {
    for (const PluginView& v : host_->plugins()) {
        const bool takes = v.enabled && std::ranges::any_of(v.links, [&](std::string_view link) {
            return link.ends_with('*') ? url.starts_with(link.substr(0, link.size() - 1)) : url == link;
        });
        if (!takes) continue;
        for (const plugin::PluginCommand& c : v.actions) {
            if (std::ranges::find(c.contexts, std::string("link")) == c.contexts.end()) continue;
            run_command(v.id, c.id, {.source = "link", .path = url});
            return true;
        }
    }
    return false;
}

void PluginController::refresh_details(const MainWindow& ui, const std::vector<PluginView>& views) {
    const PluginUi& g = ui.global<PluginUi>();
    const auto it = std::ranges::find(views, page_id_, &PluginView::id);
    if (it == views.end()) {
        page_.reset();
        page_id_.clear();
        if (!g.get_details().id.empty()) g.set_details({});
        return;
    }
    page_ = *it;
    std::vector<SettingRow> rows;
    for (std::size_t i = 0; i < it->settings.size(); ++i) rows.push_back(setting_row(static_cast<int>(i), it->settings[i]));
    // The models inside a row are new each time, so compare what a user can see.
    if (g.get_details().id != shared(it->id)) {
        settings_->set_vector(std::move(rows));
    } else {
        for (std::size_t i = 0; i < rows.size() && i < settings_->row_count(); ++i) {
            const SettingRow old = *settings_->row_data(i);
            if (same_rows(rows[i].choices, old.choices)) rows[i].choices = old.choices;  // an update can have others
            rows[i].items = old.items;
        }
        update_rows(*settings_, std::move(rows));
    }
    PluginDetails d{};
    d.id = shared(it->id);
    d.name = shared(it->name);
    d.about = shared(about(it->id, it->version, it->author, it->source));
    d.description = shared(it->description);
    d.homepage = shared(it->homepage);
    d.permissions = std::make_shared<slint::VectorModel<PluginPermission>>(permission_rows(it->permissions));
    d.settings = settings_;
    std::vector<slint::SharedString> sites;
    for (const std::string& site : it->sites) sites.push_back(shared(site));
    update_rows(*sites_, std::move(sites));
    d.sites = sites_;
    d.removable = it->removable;
    d.can_allow = it->can_allow;
    d.allowed = it->allowed_without;
    g.set_details(d);
}

void PluginController::refresh_store(const MainWindow& ui, const std::vector<PluginView>& views) {
    const plugin::Catalog catalog = host_->catalog();
    std::vector<plugin::CatalogEntry> entries = catalog.available;
    entries.append_range(catalog.installed);
    const auto lower = [](std::string text) {
        std::ranges::transform(text, text.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
        return text;
    };
    std::ranges::stable_sort(entries, {}, [&](const plugin::CatalogEntry& e) { return std::pair(!e.official, lower(e.name)); });
    std::vector<AvailablePlugin> rows;
    int headings = 0;
    int selected = -1;
    for (const plugin::CatalogEntry& e : entries) {
        AvailablePlugin r{};
        r.id = shared(e.id);
        r.name = shared(e.name);
        r.description = shared(e.description);
        r.repo = shared(e.repo);
        r.busy = busy_.contains(e.id);
        r.installed = std::ranges::contains(catalog.installed, e.id, &plugin::CatalogEntry::id);
        const auto view = std::ranges::find(views, e.id, &PluginView::id);
        r.version = shared(r.installed ? view == views.end() ? std::string() : view->version : e.version);
        if (rows.empty() || e.official != entries[rows.size() - 1].official) {
            r.heading = e.official ? "Official plugins" : "Community plugins";
            ++headings;
        }
        r.headings = headings;
        if (e.id == store_id_) {
            selected = static_cast<int>(rows.size());
            store_repo_ = e.repo;
        }
        rows.push_back(std::move(r));
    }
    const bool gone = selected < 0 && !store_id_.empty();
    if (selected < 0) {
        store_id_.clear();
        store_repo_.clear();
    }
    const PluginUi& g = ui.global<PluginUi>();
    if (rows.size() < available_->row_count()) g.set_store_index(-1);  // before the row that it means is gone
    update_rows(*available_, std::move(rows));
    g.set_store_index(selected);
    if (gone) show_repository({});
    g.set_store_status(catalog.loading && entries.empty() ? "Loading the list…" : shared(catalog.problem));
    g.set_store_asks(!store_->config().plugins.check_updates && !catalog.loading && entries.empty());
}

std::string PluginController::summary() const {
    const auto views = host_->plugins();
    const auto count = [](auto n, std::string_view what) { return std::format("{} {}", n, what); };
    std::string text = views.empty() ? "No plugins installed" : count(views.size(), views.size() == 1 ? "plugin" : "plugins");
    const auto off = std::ranges::count_if(views, [](const PluginView& v) { return !v.enabled; });
    const auto bad = std::ranges::count_if(views, [](const PluginView& v) {
        return v.enabled && (v.state == PluginState::Failed || v.state == PluginState::Blocked);
    });
    if (off > 0) text += " · " + count(off, "off");
    if (bad > 0) text += " · " + count(bad, bad == 1 ? "problem" : "problems");
    const auto updates = std::ranges::count_if(views, [](const PluginView& v) { return !v.update.empty(); });
    if (updates > 0) text += " · " + count(updates, updates == 1 ? "update" : "updates");
    return text;
}

} // namespace mpvx::app
