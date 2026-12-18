#include "app/keybinds_controller.hpp"

#include <algorithm>
#include <chrono>
#include <format>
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

KeybindRow KeybindsController::make_row(const ActionMeta& m, const Keymap& km) const {
    KeybindRow r{};
    r.is_header = false;
    r.group = slint::SharedString(m.group_label);
    r.action = static_cast<int>(std::to_underlying(m.action));
    r.label = slint::SharedString(m.label);
    std::vector<ChordView> chords;
    for (KeyChord c : km[m.action]) chords.push_back(chord_view(c));
    r.chords = std::make_shared<slint::VectorModel<ChordView>>(std::move(chords));
    r.modified = km[m.action] != Keymap::defaults()[m.action];
    r.default_text = slint::SharedString(join_chords(m.defaults));
    r.ctx_label = slint::SharedString(m.ctx_label);
    return r;
}

bool KeybindsController::matches(const ActionMeta& m, const Keymap& km) const {
    if (key_filter_) {
        return std::ranges::find(km[m.action], *key_filter_) != km[m.action].end();
    }
    if (text_filter_.empty()) return true;
    if (lower(m.label).find(text_filter_) != std::string::npos) return true;
    return std::ranges::any_of(km[m.action], [&](KeyChord c) {
        return chord_search_text(c).find(text_filter_) != std::string::npos;
    });
}

void KeybindsController::rebuild_rows() {
    const Keymap& km = store_->config().keybinds;
    std::vector<KeybindRow> rows;
    std::vector<int> actions;
    std::optional<Group> group;
    for (const ActionMeta& m : kActions) {
        if (!matches(m, km)) continue;
        // Group headers stay visible above their matching rows; empty groups are hidden.
        if (group != m.group) {
            group = m.group;
            KeybindRow h{};
            h.is_header = true;
            h.group = slint::SharedString(m.group_label);
            h.action = -1;
            h.label = slint::SharedString(upper(m.group_label));
            h.chords = std::make_shared<slint::VectorModel<ChordView>>();
            rows.push_back(std::move(h));
            actions.push_back(-1);
        }
        rows.push_back(make_row(m, km));
        actions.push_back(static_cast<int>(std::to_underlying(m.action)));
    }
    rows_->set_vector(std::move(rows));
    row_actions_ = std::move(actions);
    shown_ = km;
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
    for (std::size_t i = 0; i < row_actions_.size(); ++i) {
        if (row_actions_[i] < 0) continue;
        const auto a = static_cast<Action>(row_actions_[i]);
        if (km[a] != shown_[a]) rows_->set_row_data(i, make_row(action_meta(a), km));
    }
    shown_ = km;
    refresh_surfaces();
}

void KeybindsController::refresh_surfaces() {
    const Keymap& km = store_->config().keybinds;
    std::vector<KeybindRow> featured;
    for (Action a : kFeatured) featured.push_back(make_row(action_meta(a), km));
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
        v.action = static_cast<int>(std::to_underlying(capture_->action));
        v.slot = capture_->slot;
        v.state = capture_->state;
        v.preview = capture_->pending ? chord_view(*capture_->pending)
                    : capture_->held != Mods::None ? mods_view(capture_->held)
                                                   : empty_view();
        v.message = slint::SharedString(capture_->message);
    }
    (*ui)->set_keybind_capture(v);
}

void KeybindsController::start_capture(Action a, int slot) {
    const int bound = static_cast<int>(store_->config().keybinds[a].size());
    reject_timer_.stop();
    Capture c{};
    c.action = a;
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

    const Keymap& km = store_->config().keybinds;
    const ActionMeta& meta = action_meta(capture_->action);
    if (std::ranges::find(km[capture_->action], *chord) != km[capture_->action].end()) {
        cancel_capture();  // already bound to this action: nothing to change
        return true;
    }
    if (const auto other = km.conflict(*chord, meta.ctx, capture_->action)) {
        const ActionMeta& om = action_meta(*other);
        std::string caps;
        for (const KeyCapText& cap : format_chord_caps(*chord)) caps += (caps.empty() ? "" : " ") + cap.label;
        reject_timer_.stop();
        capture_->state = CaptureState::Conflict;
        capture_->held = Mods::None;
        capture_->pending = *chord;
        capture_->conflict_with = *other;
        capture_->message = std::format("{} is used by \"{}\" ({}).", caps, om.label, om.ctx_label);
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

void KeybindsController::commit(KeyChord chord, std::optional<Action> take_from) {
    Keymap next = store_->config().keybinds;
    if (take_from) {
        // Replace: the other action loses the chord (and shows SET if that was its last).
        Bindings& other = next[*take_from];
        erase(other, chord); // std::erase or compat::erase, found by ADL
    }
    Bindings& b = next[capture_->action];
    const auto slot = static_cast<std::size_t>(capture_->slot);
    if (slot < b.size()) {
        b[slot] = chord;
    } else if (b.size() < kMaxBindings) {
        b.push_back(chord);
    } else {
        b.back() = chord;
    }
    reject_timer_.stop();
    capture_.reset();
    publish_capture();
    store_->set_keymap(next);
}

void KeybindsController::remove(Action a, int slot) {
    cancel_capture();
    Keymap next = store_->config().keybinds;
    Bindings& b = next[a];
    if (slot < 0 || static_cast<std::size_t>(slot) >= b.size()) return;
    b.erase(b.begin() + slot);
    store_->set_keymap(next);
}

void KeybindsController::reset(Action a) {
    cancel_capture();
    Keymap next = store_->config().keybinds;
    next[a] = Keymap::defaults()[a];
    // A default chord may have been given to another action since; take it back, as Replace
    // does, so the keymap stays conflict-free.
    const Ctx ctx = action_meta(a).ctx;
    for (KeyChord c : next[a]) {
        while (const auto other = next.conflict(c, ctx, a)) erase(next[*other], c); // std:: or compat::erase via ADL
    }
    store_->set_keymap(next);
}

} // namespace mpvx::app
