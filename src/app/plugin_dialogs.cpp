#include "app/plugin_dialogs.hpp"

#include "app/plugin_rows.hpp"
#include "snap.hpp"

#include <algorithm>
#include <format>
#include <ranges>
#include <utility>

namespace mpvx::app {

using plugin::Prompt;
using plugin::RemoteFolder;

namespace {

constexpr std::size_t kMaxPlaces = 1000;

[[nodiscard]] PluginDialogKind kind_of(Prompt::Kind k) {
    switch (k) {
        case Prompt::Kind::Confirm: return PluginDialogKind::Confirm;
        case Prompt::Kind::Form: return PluginDialogKind::Form;
        case Prompt::Kind::PickFile: return PluginDialogKind::PickFile;
        case Prompt::Kind::PickFolder: return PluginDialogKind::PickFolder;
        case Prompt::Kind::SignIn: return PluginDialogKind::SignIn;
    }
    return PluginDialogKind::None;
}

[[nodiscard]] std::vector<PluginFolder> folder_rows(const std::vector<RemoteFolder>& folders) {
    std::vector<PluginFolder> rows;
    for (const RemoteFolder& f : folders) rows.push_back({shared(f.name), shared(f.detail), f.selectable});
    return rows;
}

[[nodiscard]] int count_checked(const slint::VectorModel<PluginCheck>& options) {
    int n = 0;
    for (std::size_t i = 0; i < options.row_count(); ++i) n += options.row_data(i)->checked ? 1 : 0;
    return n;
}

} // namespace

PluginDialogs::PluginDialogs(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<plugin::PluginHost> host, PickFile pick)
    : ui_(std::move(ui))
    , host_(std::move(host))
    , pick_(std::move(pick))
    , fields_(std::make_shared<slint::VectorModel<PluginField>>())
    , place_rows_(std::make_shared<slint::VectorModel<PluginFolder>>())
    , folder_rows_(std::make_shared<slint::VectorModel<PluginFolder>>())
    , trail_rows_(std::make_shared<slint::VectorModel<slint::SharedString>>()) {}

std::shared_ptr<PluginDialogs> PluginDialogs::install(const slint::ComponentHandle<MainWindow>& ui, std::shared_ptr<plugin::PluginHost> host, PickFile pick) {
    std::shared_ptr<PluginDialogs> self(new PluginDialogs(slint::ComponentWeakHandle(ui), std::move(host), std::move(pick)));
    self->wire(ui->global<PluginUi>());
    return self;
}

void PluginDialogs::wire(const PluginUi& g) {
    g.set_fields(fields_);
    g.set_places(place_rows_);
    g.set_folders(folder_rows_);
    g.set_trail(trail_rows_);
    const auto with = [weak = weak_from_this()](auto fn) {
        return [weak, fn](const auto&... args) {
            if (const auto s = weak.lock()) fn(*s, args...);
        };
    };
    using Self = PluginDialogs;
    using plugin::PluginSetting;
    using Value = std::optional<plugin::PluginSettingValue>;
    g.on_submit_dialog(with([](Self& s) { s.submit(); }));
    g.on_cancel_dialog(with([](Self& s) { s.cancel(); }));
    g.on_field_bool(with([](Self& s, int i, bool on) {
        s.set_value(i, [on](const PluginSetting&) { return Value(on); }, true);
    }));
    g.on_field_number(with([](Self& s, int i, float v) {
        s.set_value(i, [v](const PluginSetting& p) { return Value(schema::snap(static_cast<double>(v), p.min, p.max, p.step)); }, true);
    }));
    g.on_field_choice(with([](Self& s, int i, int option) {
        s.set_value(i, [option](const PluginSetting& p) {
            Value v;
            if (option >= 0 && static_cast<std::size_t>(option) < p.options.size()) v = p.options[static_cast<std::size_t>(option)].value;
            return v;
        }, true);
    }));
    // Its row stays as it is: the field has the text already.
    g.on_field_text(with([](Self& s, int i, const slint::SharedString& text) {
        s.set_value(i, [&text](const PluginSetting&) { return Value(std::string(text)); }, false);
    }));
    g.on_field_check(with([](Self& s, int i, int option, bool on) { s.check(i, option, on); }));
    g.on_field_check_all(with([](Self& s, int i, bool on) { s.check(i, -1, on); }));
    g.on_open_place(with([](Self& s, int i) { s.open_place(i); }));
    g.on_open_folder(with([](Self& s, int i) { s.open_folder(i); }));
    g.on_open_trail(with([](Self& s, int i) { s.cut_trail(static_cast<std::size_t>(std::max(i, 0)) + 1); }));
    g.on_folder_up(with([](Self& s) {
        if (s.trail_.size() > 1) s.cut_trail(s.trail_.size() - 1);
    }));
    g.on_load_more(with([](Self& s) {
        if (!s.loading_ && !s.cursor_.empty()) s.load_folders(s.cursor_);
    }));
    g.on_create_folder(with([](Self& s, const slint::SharedString& name) { s.create_folder(std::string(name)); }));
}

void PluginDialogs::refresh() {
    const auto ui = ui_.lock();
    if (!ui) return;
    const PluginUi& g = (*ui)->global<PluginUi>();
    std::vector<Prompt> prompts = host_->prompts();
    if (prompts.empty()) {
        if (prompt_) {
            prompt_.reset();
            ++question_;
            g.set_dialog({});
        }
        return;
    }
    Prompt& first = prompts.front();
    if (prompt_ && prompt_->ticket == first.ticket) {
        if (told_ == first.problem) return;  // what pick() found stays
        told_ = first.problem;
        prompt_->problem = std::move(first.problem);
        return show(g, true);
    }
    prompt_ = std::move(first);
    told_ = prompt_->problem;
    open(g);
}

void PluginDialogs::open(const PluginUi& g) {
    ++question_;
    fields_->set_vector({});
    if (prompt_->kind == Prompt::Kind::Form) show_fields();
    if (prompt_->kind == Prompt::Kind::PickFolder) {
        places_.clear();
        folders_.clear();
        trail_.clear();
        place_ = -1;
        can_create_ = false;
        load_places("");
    }
    // The system's own dialog is enough, until it gives a file that can't be used.
    const bool file = prompt_->kind == Prompt::Kind::PickFile;
    show(g, !file || !prompt_->problem.empty());
    if (file) pick();
}

void PluginDialogs::show(const PluginUi& g, bool visible) {
    PluginDialog d{};
    if (visible) {
        const Prompt& p = *prompt_;
        d.kind = kind_of(p.kind);
        d.plugin = shared(p.plugin_name);
        d.id = shared(p.plugin);
        d.title = shared(p.title);
        d.text = shared(p.text);
        d.danger = p.danger;
        d.problem = shared(p.problem);
        d.link = shared(p.link);
        d.submit = shared(p.kind == Prompt::Kind::PickFile ? "Choose another file…" : p.submit.empty() ? "OK" : p.submit);
    }
    g.set_dialog(d);
}

void PluginDialogs::submit() {
    if (!prompt_) return;
    plugin::PromptAnswer a;
    a.accepted = true;
    switch (prompt_->kind) {
        case Prompt::Kind::SignIn: return;
        case Prompt::Kind::PickFile: return pick();
        case Prompt::Kind::Confirm: break;
        case Prompt::Kind::Form:
            a.values = values_;
            for (std::size_t i = 0; i < checks_.size(); ++i) {
                if (!checks_[i]) continue;
                const plugin::PluginSetting& s = prompt_->fields[i].setting;
                auto& chosen = a.checked[s.key];
                for (std::size_t j = 0; j < s.options.size(); ++j) {
                    if (checks_[i]->row_data(j)->checked) chosen.push_back(s.options[j].value);
                }
            }
            break;
        case Prompt::Kind::PickFolder:
            if (trail_.empty() || !trail_.back().selectable) return;
            a.space = trail_.back().space;
            a.folder = trail_.back().folder;
            a.name = trail_.back().name;
            break;
    }
    host_->answer_prompt(prompt_->ticket, std::move(a));
}

void PluginDialogs::cancel() {
    if (prompt_) host_->answer_prompt(prompt_->ticket, {});
}

// --- The form ---------------------------------------------------------------------------------

const plugin::FormField* PluginDialogs::field(int index) const {
    if (!prompt_ || index < 0 || static_cast<std::size_t>(index) >= prompt_->fields.size()) return nullptr;
    return &prompt_->fields[static_cast<std::size_t>(index)];
}

void PluginDialogs::show_fields() {
    checks_.clear();
    values_.clear();
    std::vector<PluginField> rows;
    std::string group;
    for (const plugin::FormField& f : prompt_->fields) {
        const int index = static_cast<int>(rows.size());
        PluginField row{};
        row.checklist = f.checklist;
        if (f.setting.group != group) row.heading = shared(f.setting.group);
        group = f.setting.group;
        std::shared_ptr<slint::VectorModel<PluginCheck>> checks;
        if (f.checklist) {
            row.row.id = index;
            row.row.label = shared(f.setting.label);
            row.row.help = shared(f.setting.help);
            row.row.choices = std::make_shared<slint::VectorModel<slint::SharedString>>();
            row.row.items = std::make_shared<slint::VectorModel<RootItem>>();
            std::vector<PluginCheck> options;
            for (const plugin::PluginSettingOption& o : f.setting.options) options.push_back({shared(o.label), std::ranges::contains(f.checked, o.value)});
            checks = std::make_shared<slint::VectorModel<PluginCheck>>(std::move(options));
            row.checked = count_checked(*checks);
        } else {
            values_[f.setting.key] = f.setting.fallback;
            row.row = setting_row(index, {f.setting, f.setting.fallback, {}});
        }
        row.options = checks ? checks : std::make_shared<slint::VectorModel<PluginCheck>>();
        checks_.push_back(std::move(checks));
        rows.push_back(std::move(row));
    }
    fields_->set_vector(std::move(rows));
}

void PluginDialogs::set_value(int index, const std::function<std::optional<plugin::PluginSettingValue>(const plugin::PluginSetting&)>& value, bool redraw) {
    const plugin::FormField* const f = field(index);
    if (!f || f->checklist) return;
    auto v = value(f->setting);
    if (!v) return;
    if (redraw) {
        const auto i = static_cast<std::size_t>(index);
        PluginField row = *fields_->row_data(i);
        SettingRow next = setting_row(index, {f->setting, *v, {}});
        next.modified = false;  // there is nothing to reset in a dialog
        next.choices = row.row.choices;
        next.items = row.row.items;
        row.row = std::move(next);
        fields_->set_row_data(i, row);
    }
    values_[f->setting.key] = std::move(*v);
}

void PluginDialogs::check(int index, int option, bool on) {
    const plugin::FormField* const f = field(index);
    if (!f || !f->checklist) return;
    const auto i = static_cast<std::size_t>(index);
    slint::VectorModel<PluginCheck>& options = *checks_[i];
    for (std::size_t j = 0; j < options.row_count(); ++j) {
        if (option >= 0 && j != static_cast<std::size_t>(option)) continue;
        PluginCheck c = *options.row_data(j);
        if (c.checked == on) continue;
        c.checked = on;
        options.set_row_data(j, c);
    }
    PluginField row = *fields_->row_data(i);
    row.checked = count_checked(options);
    fields_->set_row_data(i, row);
}

// --- A file -----------------------------------------------------------------------------------

void PluginDialogs::pick() {
    if (picking_ || !pick_) return;
    picking_ = true;
    DialogRequest r;
    r.title = std::format("{} ({}): {}", prompt_->plugin_name, prompt_->plugin, prompt_->title);
    if (!prompt_->extensions.empty()) {
        FileFilter filter;
        for (const std::string& e : prompt_->extensions) {
            filter.name += (filter.name.empty() ? "" : ", ") + ("." + e);
            filter.globs.push_back("*." + e);
        }
        r.filters.push_back(std::move(filter));
    }
    pick_(std::move(r), [weak = weak_from_this(), ticket = prompt_->ticket](const DialogResult& result) {
        const auto s = weak.lock();
        if (!s) return;
        s->picking_ = false;
        if (!s->prompt_ || s->prompt_->ticket != ticket) {
            // Another plugin's question came meanwhile and couldn't open its dialog.
            if (s->prompt_ && s->prompt_->kind == Prompt::Kind::PickFile) s->pick();
            return;
        }
        if (result.status == DialogStatus::Unavailable || result.status == DialogStatus::Busy) {
            s->prompt_->problem = result.status == DialogStatus::Busy ? "Close the other file dialog first." : "No file picker is available.";
            if (const auto ui = s->ui_.lock()) s->show((*ui)->global<PluginUi>(), true);
            return;
        }
        plugin::PromptAnswer a;
        a.accepted = result.status == DialogStatus::Selected;
        a.file = result.path;
        s->host_->answer_prompt(ticket, std::move(a));
    });
}

// --- The folders ------------------------------------------------------------------------------

template <typename T>
std::function<void(plugin::Result<T>)> PluginDialogs::when_answered(std::function<void(PluginDialogs&, plugin::Result<T>)> fn) {
    return [weak = weak_from_this(), question = ++question_, fn = std::move(fn)](plugin::Result<T> r) {
        slint::invoke_from_event_loop([weak, question, fn, r = std::move(r)] {
            const auto s = weak.lock();
            if (!s || s->question_ != question || !s->prompt_) return;
            s->loading_ = false;
            fn(*s, r);
            s->show_folders();
        });
    };
}

void PluginDialogs::load_places(std::string cursor) {
    loading_ = true;
    folder_problem_.clear();
    host_->browse(prompt_->ticket, "", "", std::move(cursor),
                  when_answered<plugin::RemoteFolders>([](PluginDialogs& s, plugin::Result<plugin::RemoteFolders> r) {
                      if (!r) {
                          s.folder_problem_ = r.error().user_message;
                          return;
                      }
                      std::ranges::move(r->folders, std::back_inserter(s.places_));
                      if (!r->cursor.empty() && !r->folders.empty() && s.places_.size() < kMaxPlaces) return s.load_places(r->cursor);
                      if (s.places_.empty()) {
                          s.folder_problem_ = "There are no folders to choose from.";
                          return;
                      }
                      const auto wanted = std::ranges::find(s.places_, s.prompt_->space, &RemoteFolder::space);
                      s.open_place(wanted == s.places_.end() ? 0 : static_cast<int>(wanted - s.places_.begin()));
                  }));
    show_folders();
}

void PluginDialogs::open_place(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= places_.size()) return;
    place_ = index;
    trail_ = {places_[static_cast<std::size_t>(index)]};
    load_folders("");
}

void PluginDialogs::open_folder(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= folders_.size()) return;
    trail_.push_back(folders_[static_cast<std::size_t>(index)]);
    load_folders("");
}

void PluginDialogs::cut_trail(std::size_t length) {
    if (length >= trail_.size()) return;
    trail_.resize(length);
    load_folders("");
}

void PluginDialogs::load_folders(std::string cursor) {
    if (!prompt_ || trail_.empty()) return;
    if (cursor.empty()) folders_.clear();
    cursor_.clear();
    loading_ = true;
    folder_problem_.clear();
    host_->browse(prompt_->ticket, trail_.back().space, trail_.back().folder, std::move(cursor),
                  when_answered<plugin::RemoteFolders>([](PluginDialogs& s, plugin::Result<plugin::RemoteFolders> r) {
                      if (!r) {
                          s.folder_problem_ = r.error().user_message;
                          return;
                      }
                      std::ranges::move(r->folders, std::back_inserter(s.folders_));
                      s.cursor_ = std::move(r->cursor);
                      s.can_create_ = r->can_create;
                  }));
    show_folders();
}

void PluginDialogs::create_folder(const std::string& name) {
    if (!prompt_ || trail_.empty()) return;
    loading_ = true;
    folder_problem_.clear();
    host_->create_folder(prompt_->ticket, trail_.back().space, trail_.back().folder, name,
                         when_answered<RemoteFolder>([](PluginDialogs& s, plugin::Result<RemoteFolder> r) {
                             if (!r) {
                                 s.folder_problem_ = r.error().user_message;
                                 return;
                             }
                             s.trail_.push_back(std::move(*r));  // what one wants to choose
                             s.load_folders("");
                         }));
    show_folders();
}

void PluginDialogs::show_folders() {
    const auto ui = ui_.lock();
    if (!ui) return;
    const PluginUi& g = (*ui)->global<PluginUi>();
    update_rows(*place_rows_, folder_rows(places_));
    update_rows(*folder_rows_, folder_rows(folders_));
    std::vector<slint::SharedString> trail;
    for (const RemoteFolder& f : trail_) trail.push_back(shared(f.name));
    update_rows(*trail_rows_, std::move(trail));
    g.set_place(place_);
    g.set_folder_problem(shared(folder_problem_));
    g.set_folders_loading(loading_);
    g.set_more_folders(!cursor_.empty());
    g.set_can_create(can_create_ && !trail_.empty());
    g.set_can_select(!trail_.empty() && trail_.back().selectable);
}

} // namespace mpvx::app
