#include "app/keybinds_controller.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <string_view>
#include <utility>

namespace mpvx::app {

namespace {

// App Menu shortcut list (§6.8).
constexpr std::array kFeatured = {Action::PlayPause,   Action::SeekBackward, Action::SeekForward,
                                  Action::VolumeUp,    Action::VolumeDown,   Action::ToggleMute,
                                  Action::CycleAbLoop, Action::CycleSubtitles, Action::ToggleFullscreen};

constexpr auto kRejectHintDuration = std::chrono::milliseconds(2500);

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = detail::ascii_lower(c);
    return out;
}

std::string upper(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

ChordView chord_view(KeyChord c) {
    std::vector<KeyCapView> caps;
    for (const KeyCapText& cap : format_chord_caps(c)) {
        caps.push_back({slint::SharedString(cap.label), slint::SharedString(cap.a11y), cap.wide});
    }
    return {std::make_shared<slint::VectorModel<KeyCapView>>(std::move(caps)), slint::SharedString(chord_a11y(c)),
            slint::SharedString(format_chord(c))};
}

// Modifier caps only (capture preview while modifiers are held).
ChordView mods_view(Mods mods) {
    std::vector<KeyCapView> caps;
    auto all = format_chord_caps(KeyChord{U'x', mods});
    all.pop_back();  // drop the placeholder key
    for (const KeyCapText& cap : all) {
        caps.push_back({slint::SharedString(cap.label), slint::SharedString(cap.a11y), cap.wide});
    }
    return {std::make_shared<slint::VectorModel<KeyCapView>>(std::move(caps)), "", ""};
}

ChordView empty_view() { return {std::make_shared<slint::VectorModel<KeyCapView>>(), "", ""}; }

std::string join_chords(std::span<const KeyChord> chords) {
    std::string out;
    if (chords.empty()) {
        out = "none";
    } else {
        for (std::size_t i = 0; i < chords.size(); ++i) out += (i ? " or " : "") + format_chord(chords[i]);
    }
    return out;
}

std::string first_chord(const Bindings& b) { return b.empty() ? std::string() : format_chord(b.front()); }

std::string_view context_name(Ctx ctx) {
    const auto it = std::ranges::find(kActions, ctx, &ActionMeta::ctx);
    return it == std::end(kActions) ? std::string_view() : std::string_view(it->ctx_label);
}

// The modifier a modifier-key event itself stands for (the flags may not include it yet).
Mods modifier_of_key(char32_t code) {
    switch (code) {
        case 0x10: case 0x15: return Mods::Shift;   // Shift, ShiftR
        case 0x11: case 0x16: return Mods::Ctrl;    // Control, ControlR
        case 0x12: case 0x13: return Mods::Alt;     // Alt, AltGr
        case 0x17: case 0x18: return Mods::Super;   // Meta, MetaR
        default: return Mods::None;                 // CapsLock
    }
}

} // namespace

KeybindsController::KeybindsController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<ConfigStore> store)
    : ui_(std::move(ui))
    , store_(std::move(store))
    , rows_(std::make_shared<slint::VectorModel<KeybindRow>>())
    , app_menu_(std::make_shared<slint::VectorModel<KeybindRow>>()) {}

void KeybindsController::install(MainWindow& ui) {
    ui.set_keybind_rows(rows_);
    ui.set_app_menu_shortcuts(app_menu_);
    publish_capture();
    rebuild_rows();
    refresh_surfaces();
}

// --- Rows ---------------------------------------------------------------------------------------

const CommandKey* KeybindsController::command(int row) const {
    const std::size_t i = static_cast<std::size_t>(row);
    return i < kActionCount ? nullptr : &commands_[i - kActionCount];
}

const Bindings& KeybindsController::bindings(int row) const {
    const CommandKey* const c = command(row);
    return c ? c->chords : store_->config().keybinds[static_cast<Action>(row)];
}

Bindings KeybindsController::defaults(int row) const {
    const CommandKey* const c = command(row);
    return c ? c->defaults : Keymap::defaults()[static_cast<Action>(row)];
}

Ctx KeybindsController::context(int row) const {
    const CommandKey* const c = command(row);
    return c ? c->ctx : action_meta(static_cast<Action>(row)).ctx;
}

KeybindRow KeybindsController::make_row(int row) const {
    KeybindRow r{};
    r.is_header = false;
    r.action = row;
    const CommandKey* const c = command(row);
    if (c) {
        r.group = slint::SharedString(c->plugin);
        r.label = slint::SharedString(c->label);
        r.modified = store_->plugin_keybind(c->key()).has_value();  // not if something else has its default
        r.default_text = slint::SharedString(join_chords(c->defaults));
        r.ctx_label = slint::SharedString(context_name(c->ctx));
    } else {
        const ActionMeta& m = action_meta(static_cast<Action>(row));
        r.group = slint::SharedString(m.group_label);
        r.label = slint::SharedString(m.label);
        r.modified = bindings(row) != Keymap::defaults()[m.action];
        r.default_text = slint::SharedString(join_chords(m.defaults));
        r.ctx_label = slint::SharedString(m.ctx_label);
    }
    std::vector<ChordView> chords;
    for (KeyChord chord : bindings(row)) chords.push_back(chord_view(chord));
    r.chords = std::make_shared<slint::VectorModel<ChordView>>(std::move(chords));
    return r;
}

bool KeybindsController::matches(int row) const {
    const Bindings& b = bindings(row);
    if (key_filter_) return std::ranges::find(b, *key_filter_) != b.end();
    if (text_filter_.empty()) return true;
    const CommandKey* const c = command(row);
    if (lower(c ? std::string_view(c->label) : std::string_view(action_meta(static_cast<Action>(row)).label)).contains(text_filter_)) return true;
    if (c && lower(c->plugin).contains(text_filter_)) return true;
    return std::ranges::any_of(b, [&](KeyChord chord) { return chord_search_text(chord).find(text_filter_) != std::string::npos; });
}

void KeybindsController::rebuild_rows() {
    std::vector<KeybindRow> rows;
    std::vector<int> numbers;
    std::string group;  // of the row before; a plugin can have the name of a built-in group
    for (int row = 0; row < row_count(); ++row) {
        if (!matches(row)) continue;
        const CommandKey* const c = command(row);
        const std::string label = c ? c->plugin : std::string(action_meta(static_cast<Action>(row)).group_label);
        // Group headers stay visible above their matching rows; empty groups are hidden.
        if (const std::string id = c ? "plugin " + c->plugin_id : label; group != id) {
            group = id;
            KeybindRow h{};
            h.is_header = true;
            h.group = slint::SharedString(label);
            h.action = -1;
            h.label = slint::SharedString(upper(label));
            h.chords = std::make_shared<slint::VectorModel<ChordView>>();
            rows.push_back(std::move(h));
            numbers.push_back(-1);
        }
        rows.push_back(make_row(row));
        numbers.push_back(row);
    }
    rows_->set_vector(std::move(rows));
    row_actions_ = std::move(numbers);
    shown_ = store_->config().keybinds;
}

// --- Commands of plugins ------------------------------------------------------------------------

// Built-in actions come first, then what the user chose, then the defaults of plugins. A chord that
// is taken is left out (docs/plugin-system-spec.md §10.4).
void KeybindsController::resolve_commands() {
    const Keymap& km = store_->config().keybinds;
    for (CommandKey& c : commands_) c.chords.clear();
    for (const bool chosen : {true, false}) {
        for (CommandKey& c : commands_) {
            const std::optional<Bindings> custom = store_->plugin_keybind(c.key());
            if (custom.has_value() != chosen) continue;
            for (const KeyChord chord : custom ? *custom : c.defaults) {
                const bool taken = km.conflict(chord, c.ctx) || std::ranges::any_of(commands_, [&](const CommandKey& o) {
                    return contexts_overlap(o.ctx, c.ctx) && std::ranges::find(o.chords, chord) != o.chords.end();
                });
                if (!taken) c.chords.push_back(chord);
            }
        }
    }
}

void KeybindsController::set_commands(std::vector<CommandKey> commands) {
    const std::vector<CommandKey> old = std::exchange(commands_, std::move(commands));
    resolve_commands();
    if (commands_ == old) return;
    // Its rows may be other ones now.
    const auto of_plugin = [](int row) { return row >= static_cast<int>(kActionCount); };
    if (capture_ && (of_plugin(capture_->row) || of_plugin(capture_->conflict_with.value_or(0)))) cancel_capture();
    rebuild_rows();
    if (on_commands_changed) on_commands_changed(commands_);
}

std::map<std::string, Bindings> KeybindsController::custom_commands() const {
    std::map<std::string, Bindings> out;
    for (const CommandKey& c : commands_) {
        if (const auto custom = store_->plugin_keybind(c.key())) out[c.key()] = *custom;
    }
    return out;
}

void KeybindsController::set_custom_commands(const std::map<std::string, Bindings>& custom) {
    cancel_capture();
    std::vector<std::string> keys;
    for (const CommandKey& c : commands_) keys.push_back(c.key());
    for (const std::string& key : keys) {
        const auto it = custom.find(key);
        store_->set_plugin_keybind(key, it == custom.end() ? std::nullopt : std::optional(it->second));
    }
}

std::optional<int> KeybindsController::conflict(KeyChord chord, int row) const {
    const Ctx ctx = context(row);
    std::optional<Action> self;
    if (!command(row)) self = static_cast<Action>(row);
    if (const auto other = store_->config().keybinds.conflict(chord, ctx, self)) return static_cast<int>(std::to_underlying(*other));
    for (int other = static_cast<int>(kActionCount); other < row_count(); ++other) {
        const Bindings& b = bindings(other);
        if (other != row && contexts_overlap(context(other), ctx) && std::ranges::find(b, chord) != b.end()) return other;
    }
    return std::nullopt;
}

void KeybindsController::store(const std::map<int, Bindings>& changes) {
    Keymap next = store_->config().keybinds;
    std::map<std::string, std::optional<Bindings>> commands;
    for (const auto& [row, b] : changes) {
        if (const CommandKey* const c = command(row)) {
            commands[c->key()] = b == c->defaults ? std::nullopt : std::optional(b);
        } else {
            next[static_cast<Action>(row)] = b;
        }
    }
    // Either can change commands_.
    store_->set_keymap(next);
    for (const auto& [key, b] : commands) store_->set_plugin_keybind(key, b);
}

void KeybindsController::set_text_filter(std::string_view query) {
    std::string q = lower(query);
    if (q == text_filter_ && !key_filter_) return;
    text_filter_ = std::move(q);
    key_filter_.reset();
    rebuild_rows();
}

void KeybindsController::set_key_filter(KeyChord chord) {
    key_filter_ = chord;
    text_filter_.clear();
    rebuild_rows();
}

int KeybindsController::row_index(Action a) const {
    const int id = static_cast<int>(std::to_underlying(a));
    for (std::size_t i = 0; i < row_actions_.size(); ++i) {
        if (row_actions_[i] == id) return static_cast<int>(i);
    }
    return -1;
}

void KeybindsController::on_keymap_changed() {
    // Update changed rows in place, so the list does not jump. A row that no longer matches a
    // filter stays until the filter changes (removing it under the pointer would be jarring).
    const Keymap& km = store_->config().keybinds;
    const std::vector<CommandKey> old = commands_;
    resolve_commands();
    for (std::size_t i = 0; i < row_actions_.size(); ++i) {
        const int row = row_actions_[i];
        if (row < 0) continue;
        const std::size_t n = static_cast<std::size_t>(row);
        const CommandKey* const c = command(row);
        const bool changed = c ? *c != old[n - kActionCount] || rows_->row_data(i)->modified != store_->plugin_keybind(c->key()).has_value()
                               : bindings(row) != shown_[static_cast<Action>(row)];
        if (changed) rows_->set_row_data(i, make_row(row));
    }
    shown_ = km;
    refresh_surfaces();
    if (commands_ != old && on_commands_changed) on_commands_changed(commands_);
}

void KeybindsController::refresh_surfaces() {
    const Keymap& km = store_->config().keybinds;
    std::vector<KeybindRow> featured;
    for (Action a : kFeatured) featured.push_back(make_row(static_cast<int>(std::to_underlying(a))));
    app_menu_->set_vector(std::move(featured));

    if (auto ui = ui_.lock()) {
        ShortcutHints h{};
        h.toggle_sidebar = slint::SharedString(first_chord(km[Action::ToggleSidebar]));
        h.return_to_library = slint::SharedString(first_chord(km[Action::Back]));
        h.focus_search = slint::SharedString(first_chord(km[Action::FocusSearch]));
        h.open_settings = slint::SharedString(first_chord(km[Action::OpenSettings]));
        h.fullscreen = slint::SharedString(first_chord(km[Action::ToggleFullscreen]));
        h.back = slint::SharedString(first_chord(km[Action::Back]));
        (*ui)->set_shortcut_hints(h);
    }
}

// --- Capture ------------------------------------------------------------------------------------

void KeybindsController::publish_capture() {
    auto ui = ui_.lock();
    if (!ui) return;
    CaptureView v{};
    if (!capture_) {
        v.action = -1;
        v.slot = 0;
        v.state = CaptureState::Idle;
        v.preview = empty_view();
    } else {
        v.action = capture_->row;
        v.slot = capture_->slot;
        v.state = capture_->state;
        v.preview = capture_->pending ? chord_view(*capture_->pending)
                    : capture_->held != Mods::None ? mods_view(capture_->held)
                                                   : empty_view();
        v.message = slint::SharedString(capture_->message);
    }
    (*ui)->set_keybind_capture(v);
}

void KeybindsController::start_capture(int row, int slot) {
    const int bound = static_cast<int>(bindings(row).size());
    reject_timer_.stop();
    Capture c{};
    c.row = row;
    c.slot = std::clamp(slot, 0, std::min(bound, static_cast<int>(kMaxBindings) - 1));
    capture_ = std::move(c);
    publish_capture();
}

void KeybindsController::cancel_capture() {
    if (!capture_) return;
    reject_timer_.stop();
    capture_.reset();
    publish_capture();
}

void KeybindsController::reject(std::string message) {
    capture_->state = CaptureState::Rejected;
    capture_->held = Mods::None;
    capture_->pending.reset();
    capture_->conflict_with.reset();
    capture_->message = std::move(message);
    publish_capture();
    // Keep listening; the hint clears after 2.5 s.
    reject_timer_.start(slint::TimerMode::SingleShot, kRejectHintDuration, [this]() {
        if (capture_ && capture_->state == CaptureState::Rejected) {
            capture_->state = CaptureState::Listening;
            capture_->message.clear();
            publish_capture();
        }
    });
}

bool KeybindsController::capture_input(const KeyInput& in) {
    if (!capture_) return false;
    const std::string_view text(in.text);
    const char32_t cp = detail::single_code_point(text);
    Mods held = Mods::None;
    if (in.ctrl) held = held | Mods::Ctrl;
    if (in.alt) held = held | Mods::Alt;
    if (in.shift) held = held | Mods::Shift;
    if (in.meta) held = held | Mods::Super;

    // Modifier alone: update the preview, do not commit. Bare Super is rejected: the desktop
    // uses it (Super+key can still be captured).
    if (detail::is_modifier_code(cp)) {
        held = held | modifier_of_key(cp);
        if (held == Mods::Super) {
            reject("Super is used by the desktop");
            return true;
        }
        if (capture_->state != CaptureState::Conflict) {
            reject_timer_.stop();
            capture_->state = CaptureState::Listening;
            capture_->message.clear();
            capture_->held = held;
            publish_capture();
        }
        return true;
    }
    const bool bare = held == Mods::None;
    if (cp == keys::Escape && bare) {  // To bind bare Esc, edit the file.
        cancel_capture();
        return true;
    }
    if (cp == keys::Tab || cp == keys::Backtab) {
        reject("Tab is reserved for keyboard navigation");
        return true;
    }
    if (capture_->state == CaptureState::Conflict && cp == keys::Enter && bare) {
        resolve_conflict(true);
        return true;
    }

    const auto chord = normalize_key(text, in.ctrl, in.alt, in.shift, in.meta);
    if (!chord) return true;  // unusable key: keep listening

    const Bindings& own = bindings(capture_->row);
    if (std::ranges::find(own, *chord) != own.end()) {
        cancel_capture();  // already bound to this action: nothing to change
        return true;
    }
    if (const auto other = conflict(*chord, capture_->row)) {
        const KeybindRow holder = make_row(*other);
        std::string caps;
        for (const KeyCapText& cap : format_chord_caps(*chord)) caps += (caps.empty() ? "" : " ") + cap.label;
        reject_timer_.stop();
        capture_->state = CaptureState::Conflict;
        capture_->held = Mods::None;
        capture_->pending = *chord;
        capture_->conflict_with = *other;
        capture_->message = std::format("{} is used by \"{}\" ({}).", caps, std::string_view(holder.label),
                                        std::string_view(command(*other) ? holder.group : holder.ctx_label));
        publish_capture();
        return true;
    }
    commit(*chord, std::nullopt);
    return true;
}

void KeybindsController::resolve_conflict(bool replace) {
    if (!capture_ || capture_->state != CaptureState::Conflict || !capture_->pending) return;
    if (!replace) {
        cancel_capture();  // both rows restored: nothing was changed yet
        return;
    }
    commit(*capture_->pending, capture_->conflict_with);
}

void KeybindsController::commit(KeyChord chord, std::optional<int> take_from) {
    std::map<int, Bindings> changes;
    if (take_from) {
        // Replace: the other action loses the chord (and shows SET if that was its last).
        Bindings other = bindings(*take_from);
        erase(other, chord); // std::erase or compat::erase, found by ADL
        changes[*take_from] = other;
    }
    Bindings b = bindings(capture_->row);
    const auto slot = static_cast<std::size_t>(capture_->slot);
    if (slot < b.size()) {
        b[slot] = chord;
    } else if (b.size() < kMaxBindings) {
        b.push_back(chord);
    } else {
        b.back() = chord;
    }
    changes[capture_->row] = b;
    reject_timer_.stop();
    capture_.reset();
    publish_capture();
    store(changes);
}

void KeybindsController::remove(int row, int slot) {
    cancel_capture();
    const Bindings before = bindings(row);
    const auto removed = static_cast<std::size_t>(slot);
    if (slot < 0 || removed >= before.size()) return;
    Bindings after;
    for (std::size_t i = 0; i < before.size(); ++i) {
        if (i != removed) after.push_back(before[i]);
    }
    store({{row, after}});
}

void KeybindsController::reset(int row) {
    cancel_capture();
    const Bindings wanted = defaults(row);
    std::map<int, Bindings> changes{{row, wanted}};
    // A default chord may have been given to another action since; take it back, as Replace
    // does, so the keymap stays conflict-free. Not one that is a default of the other as well, which
    // only happens with plugins: resolve_commands() decides who gets it.
    const Ctx ctx = context(row);
    for (int other = 0; other < row_count(); ++other) {
        if (other == row || !contexts_overlap(context(other), ctx)) continue;
        const Bindings own = defaults(other);
        Bindings b = bindings(other);
        for (KeyChord chord : wanted) {
            if (std::ranges::find(own, chord) == own.end()) erase(b, chord); // std:: or compat::erase via ADL
        }
        if (b != bindings(other)) changes[other] = b;
    }
    store(changes);
}

} // namespace mpvx::app
