#include "app/plugin_controller.hpp"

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
    r.can_restart = view.enabled && view.state != PluginState::Stopped && view.state != PluginState::Stopping;
    return r;
}

} // namespace

PluginController::PluginController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<plugin::PluginHost> host,
                                   std::shared_ptr<ConfigStore> store)
    : ui_(std::move(ui))
    , host_(std::move(host))
    , store_(std::move(store))
    , rows_(std::make_shared<slint::VectorModel<PluginRow>>())
    , notes_(std::make_shared<slint::VectorModel<slint::SharedString>>()) {}

std::shared_ptr<PluginController> PluginController::install(const slint::ComponentHandle<MainWindow>& ui,
                                                            std::shared_ptr<plugin::PluginHost> host,
                                                            std::shared_ptr<ConfigStore> store) {
    std::shared_ptr<PluginController> self(
        new PluginController(slint::ComponentWeakHandle(ui), std::move(host), std::move(store)));
    if (auto locked = self->ui_.lock()) self->wire(**locked);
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

void PluginController::wire(MainWindow& ui) {
    const PluginUi& g = ui.global<PluginUi>();
    g.set_available(true);
    g.set_plugins(rows_);
    g.set_notes(notes_);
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
}

void PluginController::show_log(std::string id) {
    log_id_ = std::move(id);
    refresh();
}

void PluginController::refresh() {
    const auto views = host_->plugins();
    std::vector<PluginRow> rows;
    for (const PluginView& view : views) rows.push_back(row_of(view));
    // Rows that stay are updated in place, so a switch keeps its focus and animation.
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (i >= rows_->row_count()) {
            rows_->push_back(rows[i]);
        } else if (*rows_->row_data(i) != rows[i]) {
            rows_->set_row_data(i, rows[i]);
        }
    }
    while (rows_->row_count() > rows.size()) rows_->erase(rows_->row_count() - 1);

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
    return text;
}

} // namespace mpvx::app
