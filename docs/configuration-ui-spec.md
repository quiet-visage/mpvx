# Configuration & Keybinds — UI, UX & Technical Implementation Specification

> **Document Status:** `PROPOSED` (Design, Persistence, Reflection & Performance Specification)  
> **Related Specs:** [Main Media Controls UI Spec](main-media-controls-ui-spec.md) · [Video Picker UI Spec](video-picker-ui-spec.md) · [Mini Player UI Spec](mini-player-ui-spec.md)  
> **Target Toolchain & Dependencies:** C++26 with static reflection (GCC `16.2.1`, `-std=c++26 -freflection`), Slint `1.19.0` ([cmake/Dependencies.cmake](../cmake/Dependencies.cmake)), `libmpv` 2.5. **No new third-party libraries.**

This specification defines **Settings** for **mpvx**: a persistent configuration file, a full-window Settings view with breadcrumb navigation, and a **Keybinds** section where every user-facing action can be rebound. Actions with no binding show a dashed **`SET`** chip, never `null`, `None`, `—` or an empty cell.

Every setting is declared once, as an annotated C++ struct member. C++26 static reflection (P2996, P3394 annotations, P1306 expansion statements) generates everything else from that declaration: the file reader and writer, validation, the Settings rows, and the default keymap tables.

It supersedes:
- the hardcoded `if` chain in `key-scope` ([ui/app-window.slint](../ui/app-window.slint)), which becomes a table lookup (§8);
- the hardcoded shortcut list in the App Menu popover ([ui/components/popovers.slint](../ui/components/popovers.slint)), which becomes generated (§6.8).

---

## 1. Goals & Non-Goals

### 1.1 Goals
1. **One declaration per setting.** Adding a setting means adding one annotated struct member. Its file key, label, help text, range, choices and Settings row are all derived from that member. Nothing is written twice, so nothing can drift.
2. **Never block, never lose state.** Loading the config never prevents startup. Invalid values fall back to defaults and are reported. Files are written atomically and off the GUI thread.
3. **Clean, shallow navigation.** A category rail plus breadcrumbs (`Settings › Keybinds › Seeking`). Every screen can be reached in two clicks and left with one key (`Esc`).
4. **Readable keybinds.** Shortcuts are drawn as individual keycaps (`Ctrl` `B`). An unbound action shows a dashed `SET` chip that starts capture when clicked.
5. **Zero-cost when closed.** The Settings view is not instantiated until first opened. A keypress costs one O(log n) lookup and **zero heap allocations**.
6. **Standard C++26 only.** Reflection, annotations, `template for`, `std::define_static_string`, `std::define_static_array`, `std::inplace_vector`, `std::expected`, `std::to_chars` / `std::from_chars`. No TOML/JSON library, no code generator, no macros.
7. **Instant apply.** Changes take effect immediately. There is no Save or Apply button.

### 1.2 Non-Goals (v1)
- Mouse and wheel bindings (double-click fullscreen, wheel volume). These stay fixed.
- Reading mpv's own `mpv.conf` / `input.conf`. mpvx owns its file; an `mpv.conf` passthrough is v2 (§14).
- Live reload on external file edits (inotify). v1 offers **Reload from disk** (§3.6); a watcher is v2.
- Preserving hand-written comments on save (§1.3 decision 2).
- Physical-key (scancode) bindings. Slint 1.19 only exposes the produced character (§8.6).
- Per-file or per-folder profiles.

### 1.3 Resolved Decisions (2026-11-21)

| # | Question | Decision | Where specified |
| :--- | :--- | :--- | :--- |
| 1 | File format | **TOML subset** (`config.toml`). Readable, supports comments, and familiar to mpv users. JSON has no comments, and a custom INI dialect would be non-standard. | §7.2 |
| 2 | Are user comments kept on save? | **No.** mpvx owns the file and writes only values that differ from defaults (sparse). If the file had problems on load, the first save keeps the original as `config.toml.bak`. | §7.4 |
| 3 | Where does Settings live? | **A full-window overlay layer** (`settings-open`), not a third `AppViewMode`. It never changes `view-mode` or `mini-state`, so the picker and mini player state machines are untouched. | §5.1 |
| 4 | Bindings per action | **At most 2** (`std::inplace_vector<KeyChord, 2>`). This covers every current default (`Space`/`K`, `F`/`F11`, `/`/`Ctrl+F`). | §8.2 |
| 5 | Quick Settings popover vs Settings | **The popover stays session-only.** It adjusts the video being watched and is never saved, as today ([Mini Player UI Spec §3.6](mini-player-ui-spec.md)). Settings holds the saved defaults that each session starts from. The popover gains a "Defaults in Settings…" link. | §3.7 |
| 6 | Preferences vs remembered state | Preferences go to `$XDG_CONFIG_HOME/mpvx/config.toml`. Remembered UI state (last volume, sidebar open, mini corner) goes to `$XDG_STATE_HOME/mpvx/state.toml`, next to `watch-history.tsv`. Both use the same serializer. | §7.1 |
| 7 | Validation mechanism | **Ordinary code, not contracts.** File input is untrusted, so validation must always run, whatever the build's contract evaluation mode. | §7.3 |
| 8 | Toolchain | **Confirmed: GCC ≥ 16 with `-std=c++26 -freflection` is the only supported compiler.** Clang is dropped from the README. | §2.3, §9.1 |

---

## 2. Evidence (Toolchain Feature Probes)

Every C++26 and Slint capability this spec depends on was compiled and run on the project toolchain before it was written into the design.

- **Machine / toolchain:** Fedora 45, `g++ (GCC) 16.2.1 20261029`, Slint `1.19.0` prebuilt `slint-compiler` (`--edition 1.19`).
- **Recorded:** 2026-11-21.

### 2.1 C++26

| Feature | Probe | Result | Consequence for this spec |
| :--- | :--- | :--- | :--- |
| Static reflection (P2996): `^^T`, `[:m:]`, `nonstatic_data_members_of`, `enumerators_of`, `identifier_of` | Dump struct fields and enum names | ✅ with `-std=c++26 -freflection` | Field tables and enum names are generated (§7.3). |
| Expansion statements (P1306): `template for` | Iterate members and enumerators | ✅ | Per-field parse and serialize code is unrolled at compile time. |
| Annotations (P3394): `[[=value]]` on members **and on enumerators**, `annotations_of`, `extract<T>` | Read `Key`, `Range`, `Label`, `Bind` annotations | ✅ | Labels, ranges and default bindings live next to the declaration (§7.3, §8.3). |
| Annotation values must be **structural types** | `struct Key { std::string_view v; }` as an annotation | ❌ `annotation does not have structural type` | Annotation strings are stored as `const char*` from `std::define_static_string` (§7.3). |
| `std::define_static_string`, `std::define_static_array` | Build annotation strings and iterable field arrays | ✅ | — |
| Exceptions during constant evaluation | `consteval chord("Crtl+B")` throws | ✅ Build fails: `uncaught exception '"unknown modifier"'` | **Typos in default keybinds and annotations are compile errors** (§8.3). |
| `std::inplace_vector` (P0843) | `std::inplace_vector<int, 4>` | ✅ | Bindings per action use no heap (§8.2). |
| Contracts (P2900) | `pre(x > 0)` | ✅ with `-fcontracts` | Not used, see decision 7. |
| libFuzzer (`-fsanitize=fuzzer`) | Compile an `LLVMFuzzerTestOneInput` stub | ❌ `unrecognized argument to '-fsanitize=' option: 'fuzzer'` | Fuzzing uses a built-in driver plus AFL++ in GCC-plugin mode (§7.2.2). |
| Python `tomllib` (reference TOML parser for the differential oracle) | `import tomllib` | ✅ Python 3.15.2, standard library | No extra package needed (§7.2.2). |
| `#embed` (P1967) | Embed bytes into a `constexpr` array | ✅ | Not needed. Defaults come from struct initializers, not an embedded file. |

### 2.2 Slint 1.19

| Capability | Probe | Result | Consequence |
| :--- | :--- | :--- | :--- |
| Dashed outline on `Rectangle` (`border-style`) | Compile | ❌ `Unknown property border-style in Rectangle` | The `SET` chip cannot be a dashed `Rectangle` border. |
| `Path { stroke-dash-array: [4px, 3px]; }` | Compile | ✅ | Usable fallback for variable-width dashed shapes. |
| SVG `stroke-dasharray` in embedded images | Present in Slint's bundled `resvg` attribute table | ✅ | **The `SET` chip is a fixed-size SVG** (§4.4). The texture is rasterized once per scale factor and can be tinted with `colorize`. |
| `FocusScope.capture-key-pressed`, `KeyEvent.repeat`, `modifiers.meta` | Compile | ✅ | Capture mode intercepts keys before children (§4.5). Repeat-sensitive actions ignore auto-repeat (§8.4). |

### 2.3 Consequence for the Toolchain
Reflection is currently implemented in GCC 16 only. **Confirmed (2026-11-21): mpvx requires GCC ≥ 16 with `-freflection`; Clang is not supported.** CMake checks for it at configure time and fails with a clear message (§9.1). The README already states GCC 16+ only.

### 2.4 Rejected Alternatives

| Alternative | Why rejected |
| :--- | :--- |
| `toml++`, `glaze`, `nlohmann/json` | Third-party code for a single 2–8 KB file. Each needs either hand-written per-field glue or its own reflection emulation. The standard now provides both the reflection and the number conversion (`from_chars`). The subset parser we write instead is specified in §7.2.1 and fuzzed in §7.2.2. |
| X-macro field lists | Not type-safe, hard to read, and duplicate what reflection gives for free. |
| Hand-written `to_slint_*` / `from_slint_*` enum mappers (today's [src/main.cpp](../src/main.cpp)) | Replaced by a name-checked `enum_cast` (§7.5). |

---

## 3. UX Specification

### 3.1 Entry Points

| Entry | Context | Result |
| :--- | :--- | :--- |
| App Menu (`menu.svg`) → **Settings…** (first item, with shortcut keycaps) | Player, Picker | Opens the **Overview** (`Settings`), the root page whose category cards lead to each section (§3.8). |
| `Ctrl+,` (`OpenSettings`, rebindable) | Any, including while a text field has focus | Same. |
| App Menu shortcut list → **All keybinds…** | Player, Picker | Opens `Settings › Keybinds`. |
| App Menu shortcut list → a `SET` chip | Player, Picker | Opens `Settings › Keybinds`, scrolls to that row and starts capture (§4.5). |
| Quick Settings popover → **Defaults in Settings…** | Player | Opens `Settings › Playback`. |
| Config problems toast (startup, §3.6) → **Show** | Any | Opens `Settings › About` with the problems banner expanded. |

### 3.2 Layout

```
┌────────────────────────────────────────────────────────────────────────────────────────┐
│ (←)                      ⌕ Search settings                                ≡   ─   ▢   ✕ │ TopBar (56px)
├────────────────────┬───────────────────────────────────────────────────────────────────┤
│  ⚙  General        │   Settings  ›  Keybinds  ›  Seeking                                │ Breadcrumbs (28px)
│  ▶  Playback       │                                                                    │
│  ▣  Video          │   Keybinds                                         [ ↺ Reset all ] │ Page title (20px/600)
│  ♪  Audio          │   Click a shortcut to change it. Esc cancels.                      │ Page help (12px muted)
│  ㏄  Subtitles      │                                                                    │
│  ▤  Library        │   PLAYBACK                                                         │ Group label (10px/700)
│  ◱  Mini Player    │   Play / Pause                              [Space]  or  [K]       │
│ ▌⌨  Keybinds       │   Stop                                                ┆ SET ┆     │
│  ⓘ  About          │ • Next                                           [Shift] [N]       │ • = modified
│                    │                                                                    │
│                    │   SEEKING                                                          │
│                    │   Seek backward                                       [←]          │
│                    │   Seek forward                                        [→]          │
│                    │   ⋮                                                                │
└────────────────────┴───────────────────────────────────────────────────────────────────┘
```

| Region | Spec |
| :--- | :--- |
| **TopBar** (existing component, settings layout) | Left: `IconButton` `arrow-left.svg`, tooltip `"Close settings"` plus the `Back` shortcut. Centre: the existing search field with placeholder `"Search settings"`, bound to `settings-search-query`. Right: menu and window controls, unchanged. The media title is hidden. |
| **Category rail** | Reuses the raised, rounded sidebar surface from the picker (`Theme.sidebar-bg`, `Theme.sidebar-radius`, width `Theme.sidebar-width` = `240px`), so the two views share one visual frame. Items are `36px` tall with an `18px` icon and `13px` label. The active item has `Theme.popover-item-active` and a `3px` accent bar on the left. Hover uses `Theme.popover-item-hover`, `120ms`. |
| **Content pane** | A column with `max-width: Theme.settings-content-max-width` (`760px`), centred in the remaining width. Short lines read better than full-width rows on wide windows. Padding is `8px` horizontally, matching `video-picker.slint`. |
| **Breadcrumbs** | The shared `Breadcrumbs` component (§3.3), pinned above the scrolling content. |
| **Page header** | Title (`20px`, weight `600`, `Theme.text-primary`), one help line (`12px`, `Theme.text-muted`), and an optional right-aligned page action (e.g. **Reset all**). |
| **Rows** | §3.4. Groups are separated by `Theme.settings-group-gap` (`28px`) and headed by a group label in the existing popover section style (`10px`, weight `700`, `Theme.text-muted`, uppercase). |

**Width behaviour.** When the window is narrower than `880px`, the rail collapses to a `56px` icon-only strip with labels in tooltips (`Ctrl+B` toggles it, as in the picker). Content never scrolls horizontally.

### 3.3 Breadcrumbs

The breadcrumb bar shows **where you are** and is **the way back up**. It is extracted from the picker's inline implementation ([ui/components/picker/video-picker.slint](../ui/components/picker/video-picker.slint), "Breadcrumb Bar") into `ui/components/breadcrumbs.slint`, and both views use it.

**Hierarchy.**

| Location | Crumbs |
| :--- | :--- |
| Overview | `Settings` |
| Category | `Settings › Playback` |
| Category, scrolled into a group (Keybinds only, §3.5) | `Settings › Keybinds › Seeking` |
| Sub-page | `Settings › Library › Watch folder` |
| Search active | `Settings › Search "vol"` |

`Settings` (the root crumb) opens the **Overview**: a grid of category cards (§3.8). The hierarchy is real at every level, so moving up always lands somewhere meaningful.

**Visual** (unchanged from the picker, now shared):
- `chevron-right.svg` separators, `14px`, `Theme.icon-muted`, not focusable, not announced.
- Each crumb is a `26px` pill, `6px` radius, `12px` horizontal padding, hover `Theme.popover-item-hover` over `120ms`.
- Ancestors: `13px`, weight `500`, `Theme.text-muted`, pointer cursor.
- Current (last) crumb: weight `600`, `Theme.text-primary`, not clickable, `accessible-role: text`.

**Overflow.** When the crumbs are wider than the bar, the middle crumbs collapse into a `…` crumb that opens a popover listing them. The first crumb and the last crumb stay visible. The last crumb elides at `max-width: 280px`. Collapse is decided once per layout change, from `preferred-width`; it is never animated.

**Input.**

| Input | Action |
| :--- | :--- |
| Click an ancestor crumb | Navigate to it. Content scroll resets to the top. |
| `Backspace` (no text field focused) | Up one level, same as clicking the parent crumb. At `Settings` (Overview) it does nothing. This matches picker `Backspace` (navigate up). |
| `Tab` / `Shift+Tab` | Crumbs are in the focus chain, between the rail and the content. `Enter` / `Space` activates the focused crumb. |

**Accessibility.** Ancestor crumbs use `accessible-role: button` and `accessible-label: "Go to " + crumb`. The bar itself has `accessible-label: "Location: " + crumbs joined with ", "`.

### 3.4 Setting Rows (Generic)

```
  • Seek step                                            [━━━━━●───────]  10 s   ↺
    Left / Right arrows seek by this amount.
```

| Part | Spec |
| :--- | :--- |
| Height | `min-height: Theme.settings-row-height` (`52px`); grows with help text. |
| Label | `13px`, weight `500`, `Theme.text-primary`. |
| Help | `11px`, `Theme.text-muted`, at most 2 lines, elided. From the `cfg::help` annotation. |
| Modified dot | `6px` circle, `Theme.icon-accent`, `10px` left of the label, shown when the value differs from the default. |
| Reset `↺` | `rotate-ccw.svg` `IconButton` (`28px`), shown on row hover or focus **only when modified**. Tooltip: `"Reset to default (" + default + ")"`. |
| Hover | Row background `Theme.settings-row-hover` (`#ffffff0a`), `120ms`. |
| Flash | When reached from search, the row background animates `Theme.settings-flash` (`#818cf833`) → transparent over `900ms ease-out`. |

**Controls, chosen by `SettingKind`.** The kind is derived from the C++ member type and annotations (§7.3), not chosen by hand.

| `SettingKind` | Derived from | Control |
| :--- | :--- | :--- |
| `Toggle` | `bool` | `ToggleSwitch`: `36×20px` track, `16px` white knob. Off track `#ffffff26`, on track `Theme.icon-accent`. Knob slides over `150ms ease-out`. |
| `Segmented` | `enum` with ≤ 5 enumerators | Row of the existing `SettingsPill` (from `popovers.slint`, moved into a shared file). |
| `Dropdown` | `enum` with > 5 enumerators | Button showing the current choice and `chevron-down.svg`. Opens a popover list (`Theme.popover-bg`, `check.svg` on the active item). |
| `Slider` | arithmetic type with `cfg::range` | `3px` track (`Theme.seek-track`) with `Theme.icon-accent` fill. Snaps to `range.step`. Right of the slider: a value readout (`12px`, tabular) with `cfg::unit`. `Left`/`Right` keys step the value when focused. |
| `LanguageList` | `std::vector<std::string>` with `cfg::languages` | Text field with comma-separated ISO 639 codes (`jpn, eng`). Validated on commit (`Enter` or focus loss). |
| `Folder` | `std::filesystem::path` | Path text, middle-elided (`~/Videos/…/Anime`), plus a **Change…** button that opens the existing folder dialog flow. |
| `Button` | `cfg::action` | Secondary button (e.g. **Clear watch history**). If annotated `cfg::danger`, it uses the inline two-step confirm (§3.6). |

### 3.5 Keybinds Section

This section answers two questions at a glance: "what does this key do?" and "what key does this action use?"

#### 3.5.1 Row Anatomy

```
  ┌──────────────────────────────────────────────────────────────────────────────────┐
  │ • Toggle fullscreen                                   [F]   or   [F11]       ↺   │  bound (2), modified
  │   Toggle sidebar                                      [Ctrl] [B]             +   │  bound (1), hover shows +
  │   Stop                                                          ┆ SET ┆        │  unbound
  │   Cycle audio track                                 ╭ Press a key… ╮ Esc ✕       │  capturing
  └──────────────────────────────────────────────────────────────────────────────────┘
```

| Part | Spec |
| :--- | :--- |
| Row height | Fixed `48px` (required by scroll-spy, §3.5.4). |
| Label | `13px`, weight `500`, `Theme.text-primary`. From the action's `cfg::label` annotation. |
| Shortcut cluster | Right-aligned, vertically centred, `8px` before the trailing icon slot. |
| Chord | A `KeyChord` component: one `KeyCap` per key, `Theme.keycap-gap` (`3px`) apart, **no `+` glyphs**. The keycaps' grouping already shows the combination, and leaving out `+` keeps rows quiet. |
| Two chords | Separated by `or` (`10px`, `Theme.text-muted`, `8px` margins). |
| No chords | Exactly one **`SET` chip** (§4.4). Never `null`, `None`, `Unbound`, `—` or empty space. |
| Trailing icon slot (`28px`, always reserved so chords never shift) | Modified: `↺` reset, shown on hover or focus. Exactly 1 chord: `+` (`plus.svg`) to add a second binding, shown on hover or focus. Capturing: `✕` cancel. When both reset and add apply, `+` shows on chord hover and `↺` on label hover. |
| Remove a chord | Hovering or focusing a `KeyChord` shows a `14px` `x.svg` badge at its top-right corner (an overlay, so layout does not change). Clicking it, or pressing `Delete` while the chord is focused, removes that chord. Removing the last chord turns the row into `SET`. |
| Modified dot | As §3.4. "Modified" means the binding list differs from the declared default. |

The `SET` chip is reserved for "this action has no shortcut". Adding a *second* shortcut uses the plain `+` icon, so `SET` never appears on a row that already works from the keyboard.

#### 3.5.2 Key Display Names

C++ produces display names (§8.5) so the file format and the UI cannot disagree.

| Key | Keycap label | Notes |
| :--- | :--- | :--- |
| Modifiers | `Ctrl`, `Alt`, `Shift`, `Super` | Always in this order, before the key. |
| Letters | `A`–`Z` | Shown uppercase; the binding itself is case-insensitive (§8.6). |
| Digits, punctuation | `1`, `/`, `,`, `[` | The character as typed. |
| `Space` | `Space` | Wide keycap, `min-width: 52px`. |
| Arrows | `←` `→` `↑` `↓` | Glyphs, with `accessible-label` "Left arrow" etc. |
| Others | `Esc`, `Enter`, `Tab`, `Backspace`, `Del`, `Ins`, `Home`, `End`, `PgUp`, `PgDn`, `F1`–`F24` | |

#### 3.5.3 Groups (Task-Oriented)

Groups follow user tasks, not internal contexts. The context (§8.4) only drives conflict detection and appears as a muted suffix in a conflict message.

| Group | Actions (default binding in brackets; `SET` = unbound by default) |
| :--- | :--- |
| **Playback** | Play / Pause [`Space`, `K`] · Stop [`SET`] · Previous [`SET`] · Next [`SET`] · Speed up [`SET`] · Speed down [`SET`] · Reset speed [`SET`] |
| **Seeking** | Seek backward [`←`] · Seek forward [`→`] |
| **Volume** | Volume up [`↑`] · Volume down [`↓`] · Toggle mute [`M`] |
| **Tracks** | Cycle subtitles [`C`] · Cycle audio track [`SET`] · Load external subtitle [`SET`] |
| **Loop** | Cycle A/B loop [`L`] · Clear A/B loop [`SET`] · Cycle loop mode [`SET`] |
| **Window** | Toggle fullscreen [`F`, `F11`] · Toggle maximize [`SET`] · Minimize [`SET`] · Back [`Esc`] |
| **Library** | Toggle sidebar [`Ctrl+B`] · Focus search [`/`, `Ctrl+F`] · Navigate up [`Backspace`] · Refresh library [`SET`] · Open file [`SET`] · Open folder [`SET`] · Open URL [`SET`] |
| **Mini Player** | Play / Pause (mini) [`Space`] · Pause and minimize [`Ctrl+W`] |
| **General** | Open settings [`Ctrl+,`] · Media info [`SET`] · Quit [`SET`] |

Every default except `Open settings` reproduces today's `key-scope` behaviour exactly ([ui/app-window.slint](../ui/app-window.slint)), so upgrading changes nothing for existing users.

#### 3.5.4 Scroll-Spy Breadcrumb
While scrolling the Keybinds list, the last crumb follows the group whose header is at the top of the viewport (`Settings › Keybinds › Volume`). Clicking the `Keybinds` crumb scrolls to the top.

The list is one flattened model in which group headers are rows too (`is-header: true`), and **every row is `48px`**. The visible group is therefore O(1):

```slint
property <int> first-row: max(0, floor(-flick.viewport-y / Theme.keybind-row-height));
property <string> active-group: first-row < root.rows.length ? root.rows[first-row].group : "";
changed active-group => { root.group-scrolled(self.active-group); } // fires on group change only
```

C++ updates the breadcrumb model only when `active-group` changes, which happens a few times per scroll gesture, never per frame.

#### 3.5.5 Filtering
The TopBar search filters Keybinds rows by action label **and** by key name: `ctrl+b`, `space` and `f11` all match. Next to the field, a `keyboard.svg` toggle (`"Search by pressing a key"`) puts the field into capture mode. The next chord filters the list to the action(s) bound to it. This answers "what is `Ctrl+W`?" directly.

Group headers stay visible above their matching rows. Groups with no matches are hidden. With no matches, the list shows one line: `No keybinds match "…"`.

### 3.6 Feedback, Errors & Destructive Actions

| Situation | UI |
| :--- | :--- |
| Config file had problems on load | A non-blocking toast at startup: `"config.toml: 2 problems, defaults used. Show"`, auto-dismissed after `6s`. In `Settings › About`, an amber banner (`Theme.banner-warn-bg`, `1px Theme.banner-warn-border`) lists each problem as `line:col  key  message`, with **Open file** and **Reload from disk** buttons. |
| Settings cannot be saved (unwritable dir, newer schema, §7.4) | A persistent banner at the top of every Settings page: `"Changes apply to this session only: <reason>."` |
| Reset a single value | Immediate. The row's `↺` disappears. |
| **Reset all keybinds** / **Reset all settings** / **Clear watch history** | Inline two-step confirm. The button turns into `[Cancel] [Reset]`, with `Reset` in `Theme.danger` (`#f87171`) on `Theme.danger-bg`. It reverts after `4s` without action. After a reset, a toast `"Keybinds reset. Undo"` stays for `6s`, and Undo restores the previous snapshot. |
| Invalid text input (e.g. language list) | Field border becomes `Theme.danger`, a `11px` message appears below the field, and the previous value is kept. |

No modal dialogs. Every confirmation and error stays inline, next to the control that caused it.

### 3.7 Quick Settings Popover (Session-Only)
The Quick Settings popover ([ui/components/popovers.slint](../ui/components/popovers.slint), `ActivePopover.Settings`) adjusts the video being watched. Its values are **never saved**, unchanged from today ([Mini Player UI Spec §3.6](mini-player-ui-spec.md)).

| Popover section | Session value starts from |
| :--- | :--- |
| PLAYBACK SPEED | `playback.speed` |
| HARDWARE DECODING (HWDEC) | `video.hwdec` |
| ASPECT RATIO | `video.aspect` |
| MINI PLAYER | `mini.fps_cap` |

- On launch, C++ sets the popover's properties (`playback-speed`, `hwdec-mode`, `aspect-ratio`, `mini-fps-cap`) from the saved defaults in `Config`.
- A change in the popover applies to mpv or the renderer immediately through the existing callbacks (`speed-changed`, `hwdec-changed`, `aspect-changed`, `mini-fps-cap-changed`). It does **not** go through `ConfigStore`, does not mark the config dirty and is never written. Closing mpvx discards it.
- Changing a default in Settings updates the saved value. It does **not** overwrite a session value the user has already changed in the popover. If the session value still equals the old default, it follows the new default, so the change is visible right away.
- A footer link **Defaults in Settings…** (`11px`, `Theme.icon-accent`) opens `Settings › Playback`.

### 3.8 Overview Page
A responsive grid (`clamp(floor(width / 220px), 2, 4)` columns) of category cards. Each card is `card-bg`, `card-radius`, with a `1px card-border` that turns `card-border-hover` on hover, `150ms`. It shows the category icon, name, a one-line summary (`"auto-safe · aspect auto"`) and, when values differ from defaults, a count badge (`"3 changed"`, `Theme.popover-item-active`). Clicking a card opens the category.

### 3.9 Keyboard Navigation Inside Settings
These keys are **fixed** (not rebindable), so a user cannot lock themselves out of the screen used to fix bindings:

| Key | Action |
| :--- | :--- |
| `Esc` | Cancel capture → clear search → **close Settings**. |
| `Backspace` | Up one breadcrumb level (§3.3). |
| `Up` / `Down` (rail focused) | Previous / next category. |
| `Tab` / `Shift+Tab` | Rail → breadcrumbs → controls, in reading order. |
| `Enter` / `Space` | Activate the focused control. On a `KeyChord` or `SET` chip, start capture. |
| `Delete` | Remove the focused chord. |
| `Ctrl+F` or `/` | Focus settings search. |

While Settings is open, only **General**-context actions fire (§8.4). Player, Picker and Mini bindings are suppressed, because Settings has its own text fields and capture mode. Focus moves to a `2px` `Theme.focus-ring` (`#818cf8`) outline, which is shown only for keyboard focus, not for pointer clicks.

---

## 4. Keycap Components (`ui/components/settings/keycap.slint`)

### 4.1 Tokens

| Token | Value |
| :--- | :--- |
| `keycap-height` | `22px` |
| `keycap-min-width` | `22px` |
| `keycap-pad-x` | `7px` |
| `keycap-radius` | `5px` |
| `keycap-gap` | `3px` |
| `keycap-bg` | `#ffffff0f` |
| `keycap-border` | `#ffffff26` |
| `keycap-shade` | `#00000080` (1px bottom edge for depth) |
| `keycap-font-size` | `11px`, weight `600`, `Theme.text-primary` |
| `keycap-unset-stroke` | `#ffffff4d` |
| `keycap-capture-bg` | `#818cf81a` |

### 4.2 `KeyCap`

```slint
export component KeyCap inherits Rectangle {
    in property <string> label;
    in property <string> a11y;               // "Control", "Left arrow", …
    height: Theme.keycap-height;
    min-width: Theme.keycap-min-width;
    width: max(self.min-width, txt.preferred-width + 2 * Theme.keycap-pad-x);
    border-radius: Theme.keycap-radius;
    background: Theme.keycap-bg;
    border-width: 1px;
    border-color: Theme.keycap-border;
    accessible-role: text;
    accessible-label: root.a11y;

    Rectangle {                              // 1px bottom shade: keycap depth without a blurred shadow
        y: parent.height - 1px;
        height: 1px;
        x: Theme.keycap-radius;
        width: parent.width - 2 * Theme.keycap-radius;
        background: Theme.keycap-shade;
    }
    txt := Text {
        text: root.label;
        font-size: Theme.keycap-font-size;
        font-weight: 600;
        color: Theme.text-primary;
        horizontal-alignment: center;
        vertical-alignment: center;
    }
}
```

There is no `drop-shadow`: a blurred shadow on each of ~60 keycaps would be re-blurred on every repaint of the list ([Mini Player UI Spec §4.5](mini-player-ui-spec.md) rule 3).

### 4.3 `KeyChord`
A `HorizontalLayout { spacing: Theme.keycap-gap; }` over `[KeyCapView]`. Accessible label: the caps joined with " plus " (`"Control plus B"`). It hosts the remove badge (§3.5.1) and is focusable.

### 4.4 `UnsetKeyChip` (the `SET` chip)

```
  ┆‾‾‾‾‾‾‾‾‾┆
  ┆   SET   ┆    44 × 22 px, dashed 1px outline, 5px radius
  ┆_________┆
```

| Property | Idle | Hover / keyboard focus | Pressed |
| :--- | :--- | :--- | :--- |
| Outline (SVG `colorize`) | `Theme.keycap-unset-stroke` | `Theme.icon-accent` | `Theme.icon-accent` |
| Fill | transparent | `#818cf814` | `Theme.popover-item-active` |
| Text `SET` | `10px`, weight `700`, `letter-spacing: 0.6px`, `Theme.text-muted` | `Theme.icon-accent` | `Theme.icon-accent` |
| Cursor | `pointer` | | |
| Transition | `colorize`, `background` and `color` over `150ms ease-in-out` | | |

- **Implementation: a fixed-size SVG, not a `Path`.** `Rectangle` has no dashed border (§2.2). The chip's size never changes (its text is always `SET`), so the outline is a static SVG asset. Slint rasterizes it once per scale factor into a texture. Hover only changes the `colorize` tint, which needs no re-tessellation.
- `ui/assets/icons/keycap-unset.svg`. The dash period divides the rounded-rect perimeter exactly, so there is no visible seam where the dash pattern starts. Perimeter: `2·(43−10) + 2·(21−10) + 2π·5 = 119.42`; `119.42 / 22 = 5.428` → `3` dash + `2.428` gap:

```xml
<svg xmlns="http://www.w3.org/2000/svg" width="44" height="22" viewBox="0 0 44 22" fill="none">
  <rect x="0.5" y="0.5" width="43" height="21" rx="5" stroke="#000000" stroke-width="1"
        stroke-dasharray="3 2.428"/>
</svg>
```

- `stroke="#000000"` follows the existing colorize rule ([Main Media Controls UI Spec §4](main-media-controls-ui-spec.md)).
- **Fallback** if a variable-width dashed shape is ever needed: `Path { stroke-dash-array: [3px, 2.428px]; }` (verified, §2.2).
- **Accessibility:** `accessible-role: button`, `accessible-label: "Set shortcut for " + action-label`, `accessible-action-default => start capture`.
- **Click / `Enter` / `Space`:** `keybind-capture-started(action, 0)`.

### 4.5 `CaptureChip` (Listening State)

```
  ╭─────────────────╮
  │  Press a key…   │  Esc to cancel        solid 1px accent outline, accent text, pulsing
  ╰─────────────────╯
  ╭─────────────────╮
  │ [Ctrl] [Shift] … │                       live preview while modifiers are held
  ╰─────────────────╯
```

- Replaces the chord or `SET` chip in place. Width animates to fit (`120ms ease-out`). The other chord and the trailing slot do not move, because the cluster is right-aligned and the trailing slot is reserved.
- Outline `1px Theme.icon-accent`, background `Theme.keycap-capture-bg`. The text `"Press a key…"` pulses opacity `1.0 ↔ 0.55` over `900ms ease-in-out`. That is a `Text` opacity animation on a leaf element, so no layer is needed.
- Holding modifiers shows them as keycaps followed by `…`.
- Implemented with `FocusScope.capture-key-pressed` on the Settings root while `capture.state == Listening`. It intercepts every key before children and before the global dispatcher, so `Ctrl+,` or `Esc` cannot trigger their normal actions mid-capture.

**Capture rules.**

| Input while listening | Result |
| :--- | :--- |
| Modifier only (`Ctrl`, `Shift`, …) | Update the preview. Do not commit. |
| Bare `Esc` | Cancel. Restore the previous display. (To bind bare `Esc`, edit the file; `Shift+Esc` etc. can be captured.) |
| `Tab`, `Shift+Tab` | Rejected: inline hint `"Tab is reserved for keyboard navigation"`, `2.5s`. Keep listening. |
| Bare `Super` | Rejected: `"Super is used by the desktop"`. Keep listening. |
| Any other key (with or without modifiers) | Normalize (§8.6) and commit, unless it conflicts. |
| Pointer click outside the chip, or window loses focus | Cancel. |

**Conflicts.** If the chord is already bound to another action **in an overlapping context** (§8.4), the capturing row keeps its height (rows stay `48px` for scroll-spy, §3.5.4). It shows the pending chord with a `Theme.danger` outline. A conflict strip slides up from the bottom edge of the content pane (`40px`, `150ms ease-out`, `Theme.popover-bg` with a `1px Theme.banner-warn-border` top edge):

```
  Cycle audio track                                     ╭ [Ctrl] [B] ╮   ← row, danger outline
  ┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄
  ⚠ Ctrl B is used by "Toggle sidebar" (Library).        [Cancel]  [Replace]   ← sticky strip
```

- **Replace** removes the chord from the other action. If that leaves it with no chords, it becomes `SET`, and the change is visible immediately if that row is on screen. The chord is then assigned to this action.
- **Cancel** (or `Esc`) restores both rows.
- The same chord in **non-overlapping** contexts (e.g. `Space` in Player and in Mini Player) is allowed silently.

---

## 5. Slint UI Architecture

### 5.1 Layering (`ui/app-window.slint`)
`SettingsView` is inserted **between `ControlsBar` and `TopBar`** in `window-shell`, with `y: Theme.top-bar-content-height` and the remaining height. It never overlaps the TopBar, so the existing drawing order of the other layers is unchanged:

1. `VideoPicker`
2. `VideoView` (+ `MiniOverlay`)
3. `MiniPill`
4. Popover backdrop
5. `ControlsBar` (hidden while `settings-open`)
6. **`SettingsView`** (`if root.settings-open`)
7. `TopBar` (settings layout while `settings-open`)
8. `PopoverLayer`
9. Border ring

**Instantiation.** `if root.settings-open : SettingsView { … }`. The view and its models are created on open and destroyed on close, so idle playback pays nothing. Inside the view, each category page is its own `if` branch, so only one page's rows exist at a time.

**Open / close motion.** The opaque background (`Theme.picker-bg`) appears immediately. The content column slides `12px → 0` vertically over `160ms ease-out`. There is **no opacity animation on the layer**: fading an element with children can force an offscreen layer every frame ([Mini Player UI Spec §4.5](mini-player-ui-spec.md) rule 2). Closing is immediate.

**Video behind Settings.** While Settings covers the player or the mini tile, playback (audio and A/V sync) continues, but frame hand-off to the GUI is paused (§9.4). Nothing is repainted or uploaded for frames nobody can see.

### 5.2 Shared Types (`ui/theme.slint`)

```slint
export enum SettingsCategory { Overview, General, Playback, Video, Audio, Subtitles, Library, MiniPlayer, Keybinds, About }
export enum SettingKind { Toggle, Segmented, Dropdown, Slider, LanguageList, Folder, Button }

export struct SettingRow {
    id: int,                 // FieldId: index into the reflected field table (§7.3)
    kind: SettingKind,
    label: string,
    help: string,
    category-label: string,  // shown only in search results: "Playback · Seek step"
    bool-value: bool,
    number-value: float,
    min: float, max: float, step: float,
    unit: string,
    text-value: string,      // formatted value, path, or joined list
    choices: [string],
    choice-index: int,
    modified: bool,
    default-text: string,    // for the reset tooltip
    danger: bool,
    error: string,           // inline validation message, "" when valid
}

export struct KeyCapView { label: string, a11y: string, wide: bool }
export struct ChordView { caps: [KeyCapView] }
export struct KeybindRow {
    is-header: bool,         // flattened list: headers are rows too (§3.5.4)
    group: string,
    action: int,             // ActionId; -1 for headers
    label: string,
    chords: [ChordView],     // 0..2; empty ⇒ SET chip
    modified: bool,
}

export enum CaptureState { Idle, Listening, Conflict, Rejected }
export struct CaptureView {
    action: int,
    slot: int,               // 0 or 1
    state: CaptureState,
    preview: ChordView,
    message: string,         // rejection hint or conflict text
}

export struct KeyInput { text: string, ctrl: bool, alt: bool, shift: bool, meta: bool, repeat: bool }
export struct KeyContext { view: AppViewMode, mini: MiniState, popover-open: bool, text-focused: bool, settings-open: bool }

export struct ShortcutHints {     // tooltips that mention a shortcut (§6.8)
    toggle-sidebar: string, return-to-library: string, focus-search: string,
    open-settings: string, fullscreen: string, back: string,
}
export struct ConfigProblem { line: int, column: int, key: string, message: string }
```

### 5.3 `MainWindow` Additions

```slint
// --- Settings (docs/configuration-ui-spec.md §5) ---
in-out property <bool> settings-open: false;
in-out property <SettingsCategory> settings-category: SettingsCategory.General;
in property <[string]> settings-breadcrumbs: [];
in property <[SettingRow]> settings-rows: [];        // current page, or search results
in property <[KeybindRow]> keybind-rows: [];
in property <CaptureView> keybind-capture;
in-out property <string> settings-search-query: "";
in property <[ConfigProblem]> config-problems: [];
in property <string> config-readonly-reason: "";
in property <ShortcutHints> shortcut-hints;
in property <int> hud-hide-delay-ms: 2500;           // replaces the 2500 literal in the HUD timer

callback settings-opened(SettingsCategory);
callback settings-closed();
callback settings-category-selected(SettingsCategory);
callback settings-breadcrumb-clicked(int);
callback settings-group-scrolled(string);
callback settings-search-changed(string);
callback setting-bool-changed(int /* id */, bool);
callback setting-number-changed(int, float);
callback setting-choice-changed(int, int);
callback setting-text-committed(int, string);
callback setting-reset(int);
callback setting-action(int);

callback keybind-capture-started(int /* action */, int /* slot */);
callback keybind-capture-input(KeyInput) -> bool;    // true = committed or rejected (stop propagation)
callback keybind-capture-cancelled();
callback keybind-conflict-resolved(bool /* replace */);
callback keybind-removed(int /* action */, int /* slot */);
callback keybind-reset(int /* action */);
callback keybinds-reset-all();

// Global dispatcher: replaces the key-scope if-chain (§8.7). Not `pure`: it executes the action.
callback key-input(KeyInput, KeyContext) -> bool;
public function focus-search();                     // called by C++ for FocusSearch
public function toggle-sidebar();                   // called by C++ for ToggleSidebar
```

### 5.4 File Decomposition

```text
ui/components/
├── breadcrumbs.slint                 # Shared: extracted from picker, adds overflow (§3.3)
├── settings-pill.slint               # SettingsPill moved out of popovers.slint (shared)
└── settings/
    ├── settings-view.slint           # Layer root: rail + breadcrumbs + page switch + capture FocusScope
    ├── settings-rail.slint           # Category rail (collapses to icons < 880px)
    ├── overview-page.slint           # Category cards (§3.8)
    ├── setting-row.slint             # Generic row + kind switch (§3.4)
    ├── toggle-switch.slint
    ├── keybinds-page.slint           # Flattened list, scroll-spy, filter, conflict strip (§3.5)
    ├── keycap.slint                  # KeyCap, KeyChord, UnsetKeyChip, CaptureChip (§4)
    └── banner.slint                  # Problems / read-only / undo banners
```

### 5.5 New Icons (Lucide, ISC, `24×24`, `stroke="#000000"`)
`arrow-left.svg`, `keyboard.svg`, `rotate-ccw.svg`, `plus.svg`, `sliders-horizontal.svg` (General), `monitor.svg` (Video), `picture-in-picture-2.svg` (Mini Player), `info.svg` (About), `triangle-alert.svg` (banners). Existing icons are reused for Playback (`play`), Audio (`volume-2`), Subtitles (`captions`) and Library (`folder`). Plus the custom `keycap-unset.svg` (§4.4).

### 5.6 New Theme Tokens

| Token | Type | Value |
| :--- | :--- | :--- |
| `settings-content-max-width` | `length` | `760px` |
| `settings-rail-collapse-width` | `length` | `880px` (window width below which the rail collapses) |
| `settings-row-height` | `length` | `52px` |
| `keybind-row-height` | `length` | `48px` |
| `settings-group-gap` | `length` | `28px` |
| `settings-row-hover` | `color` | `#ffffff0a` |
| `settings-flash` | `color` | `#818cf833` |
| `settings-open-duration` | `duration` | `160ms` |
| `settings-flash-duration` | `duration` | `900ms` |
| `focus-ring` | `color` | `#818cf8` |
| `toggle-track-off` / `toggle-track-on` | `color` | `#ffffff26` / `#818cf8` |
| `danger` / `danger-bg` | `color` | `#f87171` / `#f8717126` |
| `banner-warn-bg` / `banner-warn-border` | `color` | `#fbbf241f` / `#fbbf2466` |
| Keycap tokens | | §4.1 |

---

## 6. Settings Inventory (v1)

Every row below is one annotated member (§7.3). **File key** = `[section]` + member name. "Today" is where the value is currently hardcoded.

### 6.1 General
| File key | Type / range | Default | Today |
| :--- | :--- | :--- | :--- |
| `interface.hud_hide_delay_ms` | `int` `[1000, 10000]` step `500`, unit `ms` | `2500` | HUD timer literal, [ui/app-window.slint](../ui/app-window.slint) |
| `interface.remember_sidebar` | `bool` | `true` | — |

### 6.2 Playback
| File key | Type / range | Default | Today |
| :--- | :--- | :--- | :--- |
| `playback.speed` | `float` `[0.25, 4.0]` step `0.05`, unit `×` | `1.0` | Hardcoded `1.0`; the popover changes it per session (§3.7) |
| `playback.seek_step_s` | `int` `[1, 60]`, unit `s` | `5` | `relative-seek-requested(±5.0)` |
| `playback.volume_step` | `int` `[1, 20]`, unit `%` | `5` | `volume ± 5.0` |
| `playback.volume_max` | enum `Normal` (100) / `Boost` (150) | `Boost` | Wheel limit 150 |
| `playback.remember_volume` | `bool` | `true` | — (last value in `state.toml`) |
| `playback.resume` | `bool`, "Resume where you left off" | `true` | Always on |
| `playback.loop_mode` | enum `Off` / `File` / `Playlist` | `Off` | `LoopMode.Off` |

### 6.3 Video
| File key | Type | Default | Today |
| :--- | :--- | :--- | :--- |
| `video.hwdec` | enum `AutoSafe` (`"auto-safe"`) / `No` / `Vaapi` / `Nvdec` | `AutoSafe` | `mpv_set_option_string("hwdec", "auto-safe")`, [src/player.cpp](../src/player.cpp) |
| `video.aspect` | enum `Auto` / `R16_9` (`"16:9"`) / `R4_3` / `R2_35` | `Auto` | Hardcoded `auto`; the popover changes it per session (§3.7) |

### 6.4 Audio & Subtitles
| File key | Type | Default | mpv option |
| :--- | :--- | :--- | :--- |
| `audio.languages` | language list | `[]` | `alang` |
| `subtitles.languages` | language list | `[]` | `slang` |
| `subtitles.visible` | `bool` | `true` | `sub-visibility` |
| `subtitles.auto_load` | enum `No` / `Exact` / `Fuzzy` | `Exact` | `sub-auto` |

### 6.5 Library
| File key | Type | Default | Today |
| :--- | :--- | :--- | :--- |
| `library.root` | `path` (Folder) | XDG Videos dir (`resolve_xdg_videos_dir`) | Fixed at startup |
| `library.thumbnails` | `bool` | `true` | Always on |
| — | Button **Clear thumbnail cache** (shows size) | | |
| — | Button **Clear watch history** (`danger`) | | |

Changing `library.root` validates that the path is an existing directory, then calls a new `LibraryService::set_root(path)`, which bumps `nav_epoch_` and rescans on T3.

### 6.6 Mini Player
| File key | Type | Default | Today |
| :--- | :--- | :--- | :--- |
| `mini.fps_cap` | enum `FullRate` / `Fps30` | `FullRate` | Hardcoded off; the popover changes it per session (§3.7) |
| `mini.corner` | enum `MiniCorner` | `BottomRight` | Last snapped corner (also kept in `state.toml` while `mini.corner_follows_last` is on) |
| `mini.corner_follows_last` | `bool` | `true` | — |

### 6.7 About
Version and build (`mpvx 0.1.0 · GCC 16.2.1 · Slint 1.19.0 · libmpv 2.5`); config path with **Copy path** and **Open in editor** (`xdg-open`, spawned off the GUI thread); **Reload from disk**; **Reset all settings** (`danger`); the problems banner (§3.6).

### 6.8 Generated Shortcut Surfaces
- **App Menu** ([ui/components/popovers.slint](../ui/components/popovers.slint)): the hardcoded `for sc in [...]` list is replaced by `[KeybindRow]` for 7 featured actions (Play/Pause, Seek ±, Volume ±, Mute, A/B loop, Subtitles, Fullscreen), drawn with the same `KeyChord` / `UnsetKeyChip` components. **All keybinds…** follows the list.
- **Tooltips** that mention keys (`"Toggle Sidebar (Ctrl+B)"` and `"Return to Library (Esc)"` in [ui/components/top-bar.slint](../ui/components/top-bar.slint)) bind to `shortcut-hints`, e.g. `"Toggle Sidebar" + (root.hints.toggle-sidebar == "" ? "" : " (" + root.hints.toggle-sidebar + ")")`. An unbound action shows no parenthesis.
- Both are refreshed by C++ on every keymap change, so a rebinding updates every surface in the same frame.

---

## 7. C++26 Configuration Backend

### 7.1 Files & Locations

| File | Path | Content | Writer |
| :--- | :--- | :--- | :--- |
| Config | `$XDG_CONFIG_HOME/mpvx/config.toml` (fallback `~/.config/mpvx/`) | Preferences + keybinds, sparse | mpvx (users may edit) |
| State | `$XDG_STATE_HOME/mpvx/state.toml` (existing `resolve_xdg_state_dir`) | Last volume, sidebar open, mini corner, window size | mpvx only |
| Backup | `config.toml.bak` | Original file, written once before overwriting a file that had problems | mpvx |

A new `resolve_xdg_config_dir()` sits next to the existing `resolve_xdg_state_dir` / `resolve_xdg_cache_dir` ([include/mpvx/library.hpp](../include/mpvx/library.hpp)), with the same `home_dir` override for tests.

### 7.2 File Format (TOML Subset)

```toml
# mpvx configuration. Written by mpvx; only values that differ from the defaults are stored.
# You can edit this file while mpvx is closed, or use Settings › About › Reload from disk.
# Comments you add are not preserved when mpvx saves.
schema = 1

[playback]
seek_step_s = 10
speed = 1.25

[video]
hwdec = "vaapi"

[subtitles]
languages = ["jpn", "eng"]

[keybinds]
next = ["Shift+N"]
toggle_mute = []          # explicitly unbound: shows SET
cycle_audio_track = ["A"]
```

**Grammar.** A file that loads with no `Error`-severity problems is valid TOML, so external tools can read it. The fuzzing oracle checks this claim (§7.2.2).
- `# comments`, blank lines, a `schema = <int>` key before any table.
- One level of `[table]` headers. No dotted keys, inline tables or arrays of tables.
- `key = value`, where keys are bare `[A-Za-z0-9_-]+`.
- Values: basic strings `"…"` (escapes `\" \\ \n \t \uXXXX`), integers (optional sign, `_` separators), floats (decimal or exponent), `true` / `false`, and arrays of strings (single- or multi-line, trailing comma allowed).
- Anything else produces a diagnostic with `line:col`, and the parser resynchronizes at the next statement (§7.2.1). Files over **256 KiB** or with invalid UTF-8 are rejected as a whole, and defaults are used.

**Keybind semantics.**
- Key = the action's enumerator name in snake_case, generated at compile time (`CycleAudioTrack` → `cycle_audio_track`).
- **Absent key** means "use the default bindings".
- **`[]`** means explicitly unbound, which shows `SET` and survives upgrades that add new defaults.
- More than 2 chords: the first 2 are kept and a diagnostic is emitted.
- Chords use the display grammar `Mod+Mod+Key` with the names from §3.5.2 (`"Ctrl+,"`, `"Shift+Esc"`, `"Left"`, `"F11"`). Arrow glyphs are also accepted when reading.

### 7.2.1 Parser (`src/toml_subset.hpp`, `src/toml_subset.cpp`)

The parser is hand-written (§2.4). It is small because the grammar is small: a single forward pass over the input with no backtracking, no recursion and no per-value heap allocation. It follows the same `std::string_view` style as the existing `parse_watch_history` and `user-dirs.dirs` parsers ([src/library.cpp](../src/library.cpp)).

**Two layers.** The parser knows TOML syntax and nothing about mpvx. The binder knows the schema and nothing about syntax. They meet at one callback:

```
 bytes ──▶ [ toml_subset::parse ] ──on_entry(section, key, Value, Pos)──▶ [ binder ] ──▶ Config
             syntax only                                                    reflection field table (§7.3)
             emits ConfigProblem                                            emits ConfigProblem
```

This lets the grammar be fuzzed on its own (§7.2.2). It also means schema changes never touch the parser.

**Interface (private header; not in `include/`):**

```cpp
namespace mpvx::toml_subset {

struct Pos { uint32_t line, column; };            // 1-based; column counts UTF-8 code points

struct StrRef { uint32_t offset, size; };         // into Scratch::text (decoded, escapes resolved)
struct StrList { uint32_t first, count; };        // into Scratch::list

using Value = std::variant<bool, int64_t, double, StrRef, StrList>;

struct Scratch {                                  // reused across parses; reserve() once
    std::string text;                             // decoded string bytes
    std::vector<StrRef> list;                     // array elements
};

enum class Severity : uint8_t { Info, Warning, Error };

struct Limits {
    uint32_t max_input_bytes   = 256 * 1024;
    uint32_t max_key_bytes     = 64;
    uint32_t max_string_bytes  = 4 * 1024;
    uint32_t max_array_items   = 64;
    uint32_t max_problems      = 100;             // then one "too many problems" entry, and stop
};

template <typename Sink>  // Sink: void(std::string_view section, std::string_view key, const Value&, Pos)
void parse(std::string_view input, Scratch&, Sink&&, std::vector<ConfigProblem>&, const Limits& = {});

} // namespace mpvx::toml_subset
```

`Value` holds offsets, not pointers, so `Scratch` can grow without dangling references. `section` and `key` are views into `input`, because bare keys need no decoding.

**Algorithm.**
1. **Pre-checks.** Reject inputs over `max_input_bytes`. Strip a UTF-8 BOM. Validate UTF-8 in one tight loop: reject overlong forms, surrogates and code points above `U+10FFFF`. Normalize nothing else.
2. **Cursor.** A single `Cursor { const char* p, *end; Pos pos; }` walks the whole buffer. Only `Cursor::advance()` moves it, and that updates `line` / `column`. Multi-line arrays are just tokens spanning newlines, not a special case.
3. **Statement loop.** Skip whitespace and newlines. `#` → skip to end of line. `[` → table header: bare key, `]`, then only whitespace or a comment before the newline. Otherwise → key statement: bare key, `=`, value, then only whitespace or a comment before the newline or EOF.
4. **Values.** Chosen by the first byte:
   - `"` → basic string. Copy bytes into `Scratch::text`, resolving `\" \\ \n \t \uXXXX`. Raw control characters (`U+0000`–`U+001F` except tab) are rejected, as in TOML.
   - `t` / `f` → `true` / `false`.
   - `[` → array of basic strings. Newlines, comments and a trailing comma are allowed between elements. Arrays of any other type are rejected (subset).
   - `+`, `-` or a digit → number. Collect the token up to whitespace, `,`, `]`, `#` or newline. Check it against the TOML number grammar: no leading zeros, `_` only between digits, exponent forms. Copy it without underscores into a 64-byte stack buffer and convert with `std::from_chars`. `inf`, `nan`, and hex/octal/binary integers are rejected (subset). Integer overflow is an error, not a wrap.
5. **Duplicates.** A second definition of a table header or of a `section.key` pair is invalid TOML. It is reported as an `Error`, and the later value still wins (§7.4). Seen keys are tracked in a small sorted `std::vector<uint64_t>` of FNV-1a hashes, with a string compare on hash match.

**Error recovery (panic mode).** On a syntax error the parser records one `Error` at the exact `Pos`. It then skips input until a line whose first non-blank byte starts a valid statement: `[`, or a bare key followed by optional blanks and `=`. Lines skipped during recovery produce no further problems. An unterminated array or string therefore yields **one** problem, not one per remaining line, and every valid statement after the bad one still loads.

**Guarantees** (asserted by the fuzzers, §7.2.2):

| Property | Mechanism |
| :--- | :--- |
| Terminates on every input | Every loop iteration advances the cursor by ≥ 1 byte or exits. In fuzz builds a step counter `assert`s it. |
| Linear time | No backtracking. Fuzz builds assert `steps ≤ 4·size + 64`, which catches quadratic behaviour deterministically instead of with a flaky timer. |
| Bounded memory | `Scratch` is bounded by input size plus `max_array_items`. There is no recursion, so stack depth is constant. |
| No out-of-bounds reads | All reads go through `Cursor::peek()` / `advance()`, which check `end`. There is no NUL-terminator assumption: an embedded `\0` is just an invalid byte. |
| Problems point into the input | Every `Pos` lies inside the input (or at EOF). |

**Severity.** `Error`: a syntax error, an invalid value or a duplicate; the default is kept. `Warning`: a value clamped to `cfg::range`, or a renamed key (`cfg::was`). `Info`: an unknown key kept in passthrough. The UI counts only `Error` and `Warning` as "problems" (§3.6).

**API split for testing.** `load_config(path)` (§7.4) reads the file and calls `parse_config(std::string_view)`. The fuzzers and unit tests call `parse_config` directly, with no filesystem involved.

### 7.2.2 Fuzzing

Config files come from the user, from dotfile repositories, and from other machines, so the parser must handle arbitrary bytes. Fuzzing tests exactly that.

**Toolchain constraint (verified 2026-11-21).** GCC 16 has no libFuzzer: `g++ -fsanitize=fuzzer` fails with `unrecognized argument to '-fsanitize=' option: 'fuzzer'`. mpvx is GCC-only (§2.3), so fuzzing uses two GCC-compatible drivers. Both share one entry point.

| Driver | Purpose | Runs | Dependency |
| :--- | :--- | :--- | :--- |
| **Built-in mutation driver** (`tests/fuzz/fuzz_driver_main.cpp`) | Deterministic smoke fuzzing plus corpus and regression replay | Every `ctest` run, under ASan + UBSan in the `dev-sanitize` preset | None (standard library: `std::mt19937_64`) |
| **AFL++** in GCC-plugin mode (`afl-g++-fast`) | Coverage-guided, long-running campaigns | Manually / nightly, via `scripts/fuzz/run-afl.sh` | Fedora package `american-fuzzy-lop` (5.03c in Fedora 45 repos; not installed on the reference machine, so plugin compatibility with GCC 16 is verified in Phase 1) |

**Entry point.** It uses the de-facto standard libFuzzer signature, so AFL++ (`libAFLDriver.a`), the built-in driver and any future Clang-based tooling can all call it:

```cpp
// tests/fuzz/fuzz_config.cpp
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view in(reinterpret_cast<const char*>(data), size);

    // 1. Totality: never crashes, never throws; always yields a usable Config.
    const auto r1 = mpvx::parse_config(in);

    // 2. Validity: every field is inside its declared domain (reflection walks all fields:
    //    cfg::range for numbers, a declared enumerator for enums, ≤ 2 chords per action).
    FUZZ_ASSERT(mpvx::fuzz::all_fields_valid(r1.config));

    // 3. Problems point into the input.
    for (const auto& p : r1.problems) FUZZ_ASSERT(mpvx::fuzz::pos_in_bounds(in, p));

    // 4. Canonical fixed point: what we write, we read back identically, without errors.
    const std::string s1 = mpvx::serialize_config(r1.config, r1.passthrough);
    const auto r2 = mpvx::parse_config(s1);
    FUZZ_ASSERT(!mpvx::fuzz::has_errors_or_warnings(r2.problems));
    FUZZ_ASSERT(r2.config == r1.config);                                  // defaulted operator==
    FUZZ_ASSERT(mpvx::serialize_config(r2.config, r2.passthrough) == s1);
    return 0;
}
```

- `FUZZ_ASSERT` calls `__builtin_trap()`, which both AFL++ and the sanitizers report as a crash with the input saved.
- Every config struct declares `bool operator==(const X&) const = default;` so oracle 4 can compare whole configs.
- Float equality is exact because the writer uses shortest round-trip `std::to_chars` and the reader rejects `nan`.

A second target, `tests/fuzz/fuzz_chord.cpp`, covers `parse_chord` and `format_chord` (§8.5): for any string `s` that parses, `parse_chord(format_chord(parse_chord(s))) == parse_chord(s)`. The same target also feeds arbitrary `KeyInput` values (text plus modifier bits) through normalization (§8.6) and asserts it never crashes and is idempotent.

**Differential oracle against a reference TOML implementation.** The built-in and AFL corpora are replayed through `scripts/fuzz/check-toml-subset.py`, which uses Python's standard-library `tomllib` (Python 3.11+; 3.15.2 on the reference machine, no extra package). For every input our parser accepts with no `Error`:
1. `tomllib.loads` must accept it too, which checks the "valid TOML" claim in §7.2.
2. Every `section.key` our parser emitted must have the same value in `tomllib`'s result.

The script also checks the reverse on inputs `tomllib` accepts that fall inside the subset: there, our parser must not report `Error`s. It runs as an optional `ctest` (`fuzz_toml_differential`) when `python3` is found, and is skipped otherwise.

**Built-in mutation driver.**
- **Seeds:** `tests/fuzz/corpus/config/*.toml`. This holds the default file, an every-field-non-default file, a keybind-heavy file, every §11.1 fixture, and one file per grammar rule.
- **Mutations, chosen with a fixed-seed `std::mt19937_64`:** bit flip; byte set to an interesting value (`0x00 0x7f 0x80 0xff " \ \n \r [ ] = # ,`); insert a dictionary token; delete, duplicate or swap a range; splice two corpus files; truncate; repeat a range to push sizes toward the 256 KiB limit (inputs are capped at 300 KiB to exercise the size check).
- **Dictionary:** `tests/fuzz/dict/config.dict` is **generated at build time** by a small reflection program (`mpvx_fuzz_dict`). It prints every section name, key, enum `cfg::name`, action key and chord name, plus TOML punctuation, so the dictionary can never drift from the schema. AFL++ uses the same file (`-x`).
- **Run:** `mpvx_fuzz_config --corpus tests/fuzz/corpus/config --regressions tests/fuzz/regressions --iterations 50000 --seed 1`. It first replays every corpus and regression file, then mutates. It is registered in ctest as `fuzz_config_smoke` and `fuzz_chord_smoke`.

**AFL++ campaign** (`scripts/fuzz/run-afl.sh`):
1. Configure a separate build directory with `CXX=afl-g++-fast`, `-DMPVX_BUILD_FUZZERS=ON` and `AFL_USE_ASAN=1 AFL_USE_UBSAN=1`.
2. Run `afl-fuzz -i tests/fuzz/corpus/config -o build/fuzz/afl -x tests/fuzz/dict/config.dict -t 50 -- ./mpvx_fuzz_config_afl`. The 50 ms per-input timeout turns any pathological slowdown into a reported hang.
3. Minimize each crash or hang with `afl-tmin` and commit it to `tests/fuzz/regressions/` with a one-line comment naming the bug. From then on, every `ctest` run replays it.
4. Periodically shrink the queue with `afl-cmin` and merge it into the seed corpus.

**CMake.** A new option `MPVX_BUILD_FUZZERS` (default `ON` when `MPVX_BUILD_TESTS` is on):
- It builds `mpvx_fuzz_config`, `mpvx_fuzz_chord` (built-in driver) and `mpvx_fuzz_dict`.
- When the compiler is `afl-g++-fast`, it also builds `*_afl` variants linked against AFL++'s `libAFLDriver.a`.
- The fuzz targets link only `mpvx_core`, with no Slint UI sources, so they build in seconds.

**Budgets & exit criteria.**

| Criterion | Target |
| :--- | :--- |
| `fuzz_config_smoke` + `fuzz_chord_smoke` wall time (`dev-sanitize`) | < 30 s combined |
| Built-in driver throughput (`dev-release`, no sanitizers) | ≥ 50 000 inputs/s on typical 1 KB inputs (consistent with the < 100 µs load budget, §9.5) |
| AFL++ campaign before Phase 1 is marked done | 24 h, or until no new paths for 2 h, with **0 crashes, 0 hangs** |
| Differential oracle | 0 disagreements over the minimized AFL queue |
| Line coverage of `src/toml_subset.cpp` from corpus + regressions replay | ≥ 95% (`gcov`) |

### 7.3 Reflection-Driven Schema (`include/mpvx/config.hpp`)

**Annotation vocabulary.** Every annotation type is structural (§2.1), and strings go through `std::define_static_string`:

```cpp
namespace mpvx::cfg {
struct text { const char* v; consteval text(std::string_view s) : v(std::define_static_string(s)) {} };
struct label : text { using text::text; };
struct help  : text { using text::text; };
struct unit  : text { using text::text; };
struct name  : text { using text::text; };   // file spelling override: enumerator AutoSafe → "auto-safe"
struct was   : text { using text::text; };   // migration alias: old "section.key"
struct range { double min, max, step; };
struct languages {};                         // vector<string> holds ISO 639 codes → LanguageList
struct danger {};
struct state {};                             // persisted to state.toml, never shown in Settings
} // namespace mpvx::cfg
```

**Schema.** Ordinary aggregates. Section names come from member identifiers.

```cpp
namespace mpvx {

enum class HwdecMode : uint8_t {
    AutoSafe [[=cfg::name("auto-safe"), =cfg::label("Auto (safe)")]],
    No       [[=cfg::name("no"),        =cfg::label("Off")]],
    Vaapi    [[=cfg::name("vaapi"),     =cfg::label("VA-API")]],
    Nvdec    [[=cfg::name("nvdec"),     =cfg::label("NVDEC")]],
};

struct PlaybackConfig {
    [[=cfg::label("Seek step"), =cfg::help("Left / Right arrows seek by this amount."),
      =cfg::range{1, 60, 1}, =cfg::unit("s")]]
    int seek_step_s = 5;

    [[=cfg::label("Volume step"), =cfg::range{1, 20, 1}, =cfg::unit("%")]]
    int volume_step = 5;

    [[=cfg::label("Resume where you left off")]]
    bool resume = true;
    // …
};

struct VideoConfig {
    [[=cfg::label("Hardware decoding"),
      =cfg::help("Auto (safe) uses the GPU only for codecs mpv considers stable.")]]
    HwdecMode hwdec = HwdecMode::AutoSafe;
    // …
};

struct Config {
    [[=cfg::label("General")]]   InterfaceConfig interface;
    [[=cfg::label("Playback")]]  PlaybackConfig  playback;
    [[=cfg::label("Video")]]     VideoConfig     video;
    // … audio, subtitles, library, mini
    Keymap keybinds;                         // custom codec (§8)
};

} // namespace mpvx
```

**What reflection generates** (all in `src/config.cpp`, the only TU that includes `<meta>` apart from `reflect.hpp` users, which keeps compile time contained):

| Artifact | How |
| :--- | :--- |
| **Field table** `static constexpr std::array<FieldInfo, N> kFields` | `consteval` walk: `nonstatic_data_members_of(^^Config)` → each section's members. A `FieldInfo` holds `{ uint64_t key_hash; FieldId id; SettingKind kind; const char* section; const char* key; const char* label; …; ParseFn parse; FormatFn format; }`. `ParseFn` / `FormatFn` are function pointers to `parse_field<^^Section, ^^member>` instantiations. The table is sorted by FNV-1a 64 of `"section.key"` at compile time, and `static_assert` rejects hash collisions. |
| **Key lookup** | `std::ranges::lower_bound` on `kFields` by hash, then a string compare to confirm: about 6 comparisons for ~40 fields. No `unordered_map`, no allocation. |
| **Kind derivation** | `bool` → Toggle; enum → Segmented/Dropdown by `enumerators_of(...).size()`; arithmetic type + `cfg::range` → Slider; `vector<string>` + `cfg::languages` → LanguageList; `filesystem::path` → Folder. An unsupported member type is a `static_assert` with the member's name in the message. |
| **Validation** | Integers and floats are clamped to `cfg::range` and snapped to `step`; enums must match a `cfg::name` or the identifier; strings must be valid UTF-8. A value out of range is clamped *and* reported. An unparseable value keeps the default and is reported. |
| **Writer** | `template for` over sections and members. A member is emitted only if `!(cfg.s.m == kDefaults.s.m)`. Numbers use shortest round-trip `std::to_chars`. Sections with no emitted members are skipped. Output for typical use is under 1 KB. |
| **Migrations** | Before the table lookup, `cfg::was` aliases are checked. A hit is applied to the new key with a `"renamed to …"` note, and the old key is not written back. |
| **Settings rows** | `rows_for(SettingsCategory)` maps `FieldInfo` + the current value to `SettingRow` (§5.2). Labels, help, ranges, units and choices (enumerator `cfg::label`s) all come from annotations. |
| **Tests** | One reflection-driven round-trip test covers every field automatically (§11.1), so adding a field cannot skip coverage. |

`kDefaults` is a `static const Config` value-initialized from the member initializers. It is not `constexpr`, because `std::vector` and `std::filesystem::path` members are not constant-initializable.

### 7.4 Load, Save & Failure Policy

```cpp
struct LoadResult {
    Config config;                           // always usable: defaults + every valid value
    std::vector<ConfigProblem> problems;
    std::vector<std::string> passthrough;    // unknown tables/keys, kept verbatim and written back
    WriteMode mode;                          // Normal, ReadOnly{reason}
};

[[nodiscard]] LoadResult parse_config(std::string_view content) noexcept;      // pure; used by tests and fuzzers
[[nodiscard]] LoadResult load_config(const std::filesystem::path& path) noexcept; // read + parse_config
[[nodiscard]] std::string serialize_config(const Config&, std::span<const std::string> passthrough);
```

| Situation | Behaviour |
| :--- | :--- |
| File missing | Defaults. Nothing is written until the first change. |
| Unknown key / table | Kept in `passthrough` and written back unchanged (forward compatibility with newer builds), plus an informational diagnostic. |
| Duplicate key | The last one wins, with a diagnostic. |
| `schema` newer than supported | Known keys are read; **`mode = ReadOnly{"written by a newer mpvx"}`**, so the newer file is never overwritten. A banner explains this (§3.6). |
| Config dir not writable | `ReadOnly{strerror}`. Changes apply for the session. |
| `config.toml` is a symlink (dotfile managers) | Resolve with `std::filesystem::canonical`, write the temp file **in the target's directory**, then `rename` over the target. The link is preserved. |
| Write | `write_file_atomic` ([src/library.cpp](../src/library.cpp)) extended with `fsync(tmp)` before `rename` and `fsync(dir)` after, so a crash cannot leave a zero-length config. |

### 7.5 Enum Mapping by Name (`include/mpvx/reflect.hpp`)

```cpp
template <typename E> requires std::is_enum_v<E>
consteval std::size_t enum_count() { return std::meta::enumerators_of(^^E).size(); }

template <typename E> requires std::is_enum_v<E>
constexpr std::string_view enum_name(E e) noexcept;               // cfg::name or identifier

template <typename E> requires std::is_enum_v<E>
constexpr std::optional<E> enum_from_name(std::string_view) noexcept;

// Cast between two enums with identical enumerator names (e.g. mpvx::LoopMode ↔ Slint LoopMode).
// static_assert fails at compile time if the two name sets differ, so they cannot drift.
template <typename To, typename From> requires std::is_enum_v<To> && std::is_enum_v<From>
constexpr To enum_cast(From) noexcept;
```

`enum_cast` replaces `to_slint_loop_mode`, `to_slint_ab_state`, `to_slint_nav_kind` and the rest in [src/main.cpp](../src/main.cpp). Slint-generated enums are ordinary C++ `enum class`es, so reflection sees them.

---

## 8. Keymap & Dispatch

### 8.1 Actions
`enum class Action : uint16_t` in `include/mpvx/keymap.hpp`, one enumerator per row in §3.5.3. Each enumerator carries its label, group, context, repeat policy and default chords:

```cpp
enum class Action : uint16_t {
    PlayPause [[=cfg::label("Play / Pause"), =Group::Playback, =Ctx::Player,
                =bind("Space"), =bind("K")]],
    Stop      [[=cfg::label("Stop"), =Group::Playback, =Ctx::Player]],          // no bind → SET
    SeekBackward [[=cfg::label("Seek backward"), =Group::Seeking, =Ctx::Player,
                   =Repeat::Allow, =bind("Left")]],
    ToggleSidebar [[=cfg::label("Toggle sidebar"), =Group::Library, =Ctx::Picker,
                    =bind("Ctrl+B")]],
    OpenSettings  [[=cfg::label("Open settings"), =Group::General, =Ctx::Global,
                    =bind("Ctrl+,")]],
    // …
};
inline constexpr std::size_t kActionCount = enum_count<Action>();
```

`bind(std::string_view)` is `consteval` and returns a `Bind{KeyChord}`. **A malformed chord string fails the build** with a message such as `uncaught exception "unknown modifier"` (verified, §2.1).

### 8.2 Data Structures

```cpp
enum class Mods : uint8_t { None = 0, Ctrl = 1, Alt = 2, Shift = 4, Super = 8 };

struct KeyChord {
    char32_t key{};        // normalized: lowercase letter, printable char, or Slint Key code point
    Mods mods{};
    [[nodiscard]] constexpr uint32_t packed() const noexcept {   // 21-bit scalar << 4 | mods
        return (static_cast<uint32_t>(key) << 4) | std::to_underlying(mods);
    }
    friend constexpr bool operator==(KeyChord, KeyChord) = default;
};

using Bindings = std::inplace_vector<KeyChord, 2>;              // no heap

struct Keymap {
    std::array<Bindings, kActionCount> bindings;                // indexed by Action
    [[nodiscard]] static Keymap defaults() noexcept;            // from annotations, constant-initialized
};
```

`Keymap` is a fixed-size value of about 1 KB (~40 actions × 24 bytes). Snapshot, undo and compare are plain copies.

### 8.3 Compile-Time Guarantees
- `Keymap::defaults()` is built by a `consteval` walk over `enumerators_of(^^Action)` and their `Bind` annotations.
- `static_assert(no_default_conflicts())`: no two actions in **overlapping contexts** (§8.4) share a default chord. **A conflicting default fails the build.**
- `static_assert` that every enumerator has a `cfg::label`, a `Group` and a `Ctx`.

### 8.4 Contexts & Resolution

| Context | Active when | Overlaps |
| :--- | :--- | :--- |
| `Global` | Always (but see the text-field rule below) | all |
| `Player` | `view == Player`, Settings closed | Global |
| `Picker` | `view == Picker`, Settings closed | Global, Mini |
| `Mini` | `view == Picker && mini != Hidden`, Settings closed | Global, Picker |
| `Settings` | Settings open (fixed keys only, §3.9) | Global |

- **Resolution order:** `Mini` → `Picker` | `Player` → `Global`. The first table containing the chord wins.
- **Text-field rule:** while a text field has focus (`KeyContext.text-focused`), only chords containing `Ctrl`, `Alt` or `Super` are dispatched. Bare printable keys and `Backspace` go to the field.
- **Repeat:** an action without `Repeat::Allow` ignores `KeyInput.repeat == true`, so holding `F` cannot flicker fullscreen. Seek and volume actions allow repeat.
- **Back (`Esc`)** keeps today's layered behaviour as a single action: close popover → exit fullscreen → return to library (Player); clear search → return to player (Picker); expand (Mini).

### 8.5 Dispatcher

```cpp
class KeyDispatcher {
public:
    void rebuild(const Keymap&);                         // on load and on every edit; reserve() once
    [[nodiscard]] std::optional<Action> resolve(KeyChord, ContextMask, bool repeat) const noexcept;
private:
    struct Entry { uint32_t packed; Action action; };
    std::array<std::vector<Entry>, kContextCount> tables_; // sorted by packed; ≤ 64 entries each
};
```

- `resolve` does a binary search per active context: at most 4 contexts × about 6 comparisons, **no allocation, no locks, GUI thread only**.
- `rebuild` runs only when the keymap changes.
- Display helpers: `format_chord(KeyChord) -> std::inplace_vector<KeyCapView-like, 5>` and `parse_chord(std::string_view) -> std::expected<KeyChord, ChordError>` share one name table with the `consteval` `bind()`. The UI, the file format and the defaults therefore use the same spelling.

### 8.6 Normalization (Slint `KeyEvent` → `KeyChord`)
1. `text` empty or a lone modifier → no chord (the capture preview only).
2. Letters: lowercase `key`. `Shift` comes **only** from `modifiers.shift`, so `CapsLock` never changes the match. (Today's code matches `"k" || "K"` for the same reason.)
3. Printable non-letters (`/`, `?`, `,`): **drop `Shift`**. The produced character already encodes it and differs by layout (`?` is `Shift+/` on US but not on other layouts). Bind `"?"`, not `"Shift+/"`.
4. Special keys: Slint's `Key` namespace code points (`Key.F11`, `Key.LeftArrow`, …) map to the names in §3.5.2. A unit test round-trips every `Key` constant.
5. `meta` → `Super`.

**Known limitation.** Slint 1.19 delivers characters, not scancodes. On a non-Latin layout (e.g. Cyrillic), `K` arrives as `л`. The second binding slot lets a user bind both. Physical-key bindings need Slint support and are out of scope.

### 8.7 Wiring (Replaces the `key-scope` If-Chain)

```slint
key-scope := FocusScope {
    enabled: root.active-popover != ActivePopover.OpenUrlModal;
    key-pressed(event) => {
        root.reset-hud-timer();
        return root.key-input(
            { text: event.text, ctrl: event.modifiers.control, alt: event.modifiers.alt,
              shift: event.modifiers.shift, meta: event.modifiers.meta, repeat: event.repeat },
            { view: root.view-mode, mini: root.mini-state, popover-open: root.active-popover != ActivePopover.None,
              text-focused: top-bar.search-focused, settings-open: root.settings-open })
            ? EventResult.accept : EventResult.reject;
    }
}
```

**Inside Settings**, focus is within `SettingsView`, so `key-scope` (a sibling, not an ancestor) does not receive keys. The `SettingsView` root `FocusScope` handles the fixed keys (§3.9) and capture (§4.5). It forwards every other key to the same `root.key-input(…)` with `settings-open: true`, so only Global actions resolve.

C++ (`on_key_input`): normalize → `dispatcher.resolve` → `execute(Action)`, a `switch` compiled with `-Wswitch-enum` so a new enumerator without a handler is a warning. Handlers call the existing C++ paths (`player->toggle_pause()`, the mini expand path, …) or the new `MainWindow` public functions (`invoke_focus_search()`, `invoke_toggle_sidebar()`, `invoke_cycle_subtitles()`). The whole path runs synchronously on the GUI thread, which today's Slint-side `if` chain also does.

---

## 9. Integration, Threading & Performance

### 9.1 Build (`CMakeLists.txt`)

```cmake
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS "-std=c++26 -freflection")
check_cxx_source_compiles([[
#include <meta>
enum class E { A [[=1]] };
int main() { static_assert(std::meta::enumerators_of(^^E).size() == 1); }
]] MPVX_HAS_REFLECTION)
unset(CMAKE_REQUIRED_FLAGS)
if(NOT MPVX_HAS_REFLECTION)
    message(FATAL_ERROR "mpvx requires C++26 static reflection (P2996/P3394): GCC 16+ with -freflection")
endif()
target_compile_options(mpvx_core PUBLIC -freflection)
```

- `src/config.cpp`, `src/toml_subset.cpp` and `src/keymap.cpp` are added to `mpvx_core`.
- `tests/test_config.cpp`, `tests/test_keymap.cpp` and `tests/test_settings_ui.cpp` are added to the test target.
- Fuzz targets under `MPVX_BUILD_FUZZERS` (§7.2.2): `mpvx_fuzz_config`, `mpvx_fuzz_chord`, `mpvx_fuzz_dict`, plus `*_afl` variants when built with `afl-g++-fast`.

### 9.2 Startup
1. `main()` resolves the paths and calls `load_config` and `load_state` on the **main thread, before `MainWindow::create()`**. The files are small (one `read` each), and the values are needed for the first frame.
2. `Player::initialize()` receives `const Config&` and sets `hwdec`, `alang`, `slang`, `sub-auto` and `sub-visibility` via `mpv_set_option_string` **before `mpv_initialize`**. The first file never starts with the wrong decoder.
3. Initial UI properties are set from `Config` / `State` (`hud-hide-delay-ms`, `sidebar-open`, `mini-corner`, `shortcut-hints`, …).
4. If `problems` is non-empty, the toast is shown (§3.6).

### 9.3 Change Pipeline (GUI Thread → T3)

```
 Slint row callback ──▶ ConfigStore::set(FieldId, value)          [GUI thread]
                          ├─ validate / clamp (FieldInfo.parse)
                          ├─ apply hook: mpv_set_property_async / renderer / UI property
                          ├─ update the one SettingRow (VectorModel::set_row_data)
                          └─ arm debounce slint::Timer (400 ms, restarts on each change)
 debounce fires ───────▶ serialize_config()  (< 50 µs, ~1 KB)      [GUI thread]
                          └─ push WriteConfig{path, std::string} ─▶ T3 (existing lock-free queue)
 T3 ──────────────────▶ write_file_atomic + fsync                  [persistence worker]
```

- No new threads. Config writes join the existing T3 persistence worker (`LibraryService` command queue, [include/mpvx/library.hpp](../include/mpvx/library.hpp)) as a new `WriteConfig` command. T3 already owns watch-history and index flushes ([Video Picker UI Spec §9](video-picker-ui-spec.md)).
- **No synchronous mpv calls on the GUI thread** (existing rule). Apply hooks use `mpv_set_property_async` only.
- On shutdown, a pending debounce is flushed by sending its `WriteConfig` before T3's existing shutdown flush.
- **Slider drags** apply live (throttled to one apply per frame by Slint's event delivery), but the debounce means a drag produces one disk write.

### 9.4 Video Behind Settings (`VideoRenderer`)
`void set_handoff_paused(bool) noexcept` is a new atomic flag, **independent of** `suspend_output()` / `resume_output()` ([Mini Player UI Spec §7.1](mini-player-ui-spec.md)), so a `FILE_LOADED` while Settings is open cannot un-pause it. While set, `render_frame()` still renders (vo_libmpv pacing and A/V sync stay untouched, the same reasoning as [Mini Player UI Spec §7.6](mini-player-ui-spec.md)) but skips the GUI hand-off. On close: `set_handoff_paused(false)` + `request_redraw()`.

### 9.5 Performance Budget & Acceptance Criteria
Measured on the reference machine of [Mini Player UI Spec §2.1](mini-player-ui-spec.md) (i5-1135G7).

| Metric | Budget | How to measure |
| :--- | :--- | :--- |
| `load_config` (typical 1 KB file) | **< 100 µs** | Catch2 `BENCHMARK` |
| `load_config` (worst-case 256 KiB file) | < 5 ms | Catch2 `BENCHMARK` |
| `serialize_config` (all fields non-default) | < 50 µs | Catch2 `BENCHMARK` |
| `KeyDispatcher::resolve` | **< 50 ns**, **0 allocations** | `BENCHMARK` + counting allocator (`operator new` hook) in the test |
| Keypress → action (Slint callback + resolve + execute) | No measurable change vs today's `if` chain | `SLINT_DEBUG_PERFORMANCE=console`, key auto-repeat on seek |
| Settings open: first frame | **≤ 16.7 ms** | `SLINT_DEBUG_PERFORMANCE`, 20 opens, Keybinds page (largest) |
| Category switch | ≤ 16.7 ms, 0 dropped frames | Same |
| Scroll Keybinds list | 0 frames > 16.7 ms over 10 fling gestures | Same |
| Memory with Settings closed | **0 bytes** of Settings UI state (the view is not instantiated) | Heap profile before and after open/close |
| Disk writes during a 3 s slider drag | **1** | `strace -e trace=renameat2` |
| `src/config.cpp` compile time (`-O2`) | < 8 s | `time make src/config.cpp.o` (guards reflection cost) |

---

## 10. Edge Cases

| Case | Behaviour |
| :--- | :--- |
| Unbinding `Open settings` | Allowed. Settings stays reachable from the App Menu, so no lockout. |
| Unbinding `Back` (`Esc`) | Allowed. The TopBar back and library buttons still work. Inside Settings, `Esc` is fixed (§3.9). |
| Binding a chord the desktop grabs (e.g. `Super+…`) | Accepted. If the compositor eats it, it never reaches mpvx. Bare `Super` is rejected in capture (§4.5). |
| File binds one chord to two actions in overlapping contexts | The later entry in file order wins; the earlier action loses that chord (and may become `SET`), with a diagnostic. |
| Unknown action name under `[keybinds]` | Passthrough (§7.4), so a newer build's actions survive. |
| Capture started, then playback ends / file loads | Capture continues. Keymap state is independent of playback. |
| Settings opened while the mini tile is mid-morph | The morph completes underneath (Slint animations keep running). Hand-off is paused once Settings covers the tile. The render target logic is unchanged ([Mini Player UI Spec §5.3](mini-player-ui-spec.md)). |
| Settings opened from fullscreen | Settings fills the fullscreen window. `Esc` closes Settings first; a second `Esc` exits fullscreen (Back action). |
| `library.root` set to a removed drive | Validation fails inline. On a later launch, a missing root shows the picker's existing empty state plus a Settings link. |
| Reload from disk with unsaved debounce pending | The pending write is cancelled first, then the file is loaded. The disk version wins, because the user asked for it. |
| Undo after Reset all, then another change | The undo snapshot is discarded on the next change. The toast closes. |
| Window narrower than `880px` | Rail collapses to icons (§3.2). Breadcrumbs collapse middle crumbs (§3.3). |
| Very long action label / localized text (future) | The label elides. The shortcut cluster never shrinks below its content, so keycaps are never clipped. |

---

## 11. Testing & Verification

### 11.1 Unit Tests (`tests/test_config.cpp`)

| Test case | Tag | Verifies |
| :--- | :--- | :--- |
| `"Config default serializes to header only"` | `[config]` | `serialize_config(Config{})` contains only the comment header and `schema = 1`. |
| `"Every field round-trips"` | `[config][reflect]` | `template for` over all fields: set each to a non-default sample (`range.max`, the last enumerator, `!default`), serialize, parse, compare. **Adding a field adds coverage automatically.** |
| `"Grammar: accepted subset"` | `[config][parse]` | Strings with escapes, `_` in integers, exponents, multi-line arrays, trailing commas, CRLF line endings. |
| `"Grammar: diagnostics with line:col"` | `[config][parse]` | Inline table, dotted key, bad escape, unterminated string, non-UTF-8: each yields one problem at the correct position, and other keys still load. |
| `"Range clamp and enum names"` | `[config]` | `seek_step_s = 999` → `60` + problem; `hwdec = "auto-safe"` ↔ `HwdecMode::AutoSafe`; unknown enum → default + problem. |
| `"Passthrough survives save"` | `[config]` | Unknown table/key written back verbatim. |
| `"Newer schema is read-only"` | `[config]` | `schema = 99` → `WriteMode::ReadOnly`; no write is issued. |
| `"Migration aliases"` | `[config]` | A `cfg::was` key loads into the new field and is not written back. |
| `"Atomic write keeps symlink"` | `[config][io]` | Symlinked `config.toml` → target updated, link intact; a `.bak` is created once when problems existed. |
| `"enum_cast parity"` | `[reflect]` | `enum_cast<LoopMode>(mpvx::LoopMode::File)`. A deliberately mismatched pair is shown not to compile (compile-fail test via `try_compile`). |
| Benchmarks | `[!benchmark]` | §9.5 rows. |

### 11.2 Unit Tests (`tests/test_keymap.cpp`)

| Test case | Verifies |
| :--- | :--- |
| `"Defaults match legacy key-scope"` | Each pre-existing shortcut (`Space`, `K`, arrows, `M`, `F`, `F11`, `L`, `C`, `Esc`, `Ctrl+B`, `/`, `Ctrl+F`, `Backspace`, `Ctrl+W`, mini `Space`) resolves to the same action in the same context as today. |
| `"Chord parse/format round-trip"` | Every Slint `Key` constant and every printable ASCII character. |
| `"Normalization"` | CapsLock (`"K"` without shift → `k`); `Shift` dropped for `?`; `meta` → `Super`. |
| `"Context overlap matrix"` | `Space` in Player and in Mini both allowed; `Ctrl+B` in Picker vs Mini conflicts; Global conflicts with everything. |
| `"Repeat policy"` | `repeat = true` resolves for seek, not for fullscreen. |
| `"Text-field rule"` | `text-focused`: `/` not dispatched, `Ctrl+,` dispatched. |
| `"File semantics"` | Absent key → default; `[]` → empty (renders `SET`); 3 chords → first 2 + problem. |
| `"Zero allocations in resolve"` | Counting `operator new` hook stays at 0 across 10⁵ resolves. |

### 11.3 Headless Slint UI Tests (`tests/test_settings_ui.cpp`, same harness as [tests/test_picker_ui.cpp](../tests/test_picker_ui.cpp))

| Test case | Verifies |
| :--- | :--- |
| `"Settings opens and closes without touching view state"` | `view-mode` and `mini-state` unchanged across open/close from Player, Picker, Tile and Pill. |
| `"Breadcrumbs reflect location"` | Model contents for Overview, category, scroll-spy group, sub-page and search. Clicking an ancestor crumb navigates; `Backspace` goes up; the last crumb is not clickable. |
| `"Unbound action shows SET chip"` | For an action with no bindings, an element with `accessible-label == "Set shortcut for Stop"` exists. **No element under the row has text `"null"`, `"None"`, `"—"` or `""` in the shortcut slot.** |
| `"Capture flow"` | Click `SET` → `CaptureState.Listening` → dispatch `Ctrl` + `J` key events → the row shows `[Ctrl] [J]`; `Esc` mid-capture restores `SET`; `Tab` is rejected with the hint. |
| `"Conflict strip"` | Capture `Ctrl+B` on another Picker action → conflict strip shown; **Replace** → `Toggle sidebar` row shows `SET`, the tooltip hint is cleared, and the App Menu updates. |
| `"Esc order in Settings"` | Capture → search → close. |
| `"Global shortcuts suppressed in Settings"` | `Space` does not invoke `play-pause-clicked` while `settings-open`. |
| `"Quick Settings popover is session-only"` | Clicking the `1.5x` pill sets mpv speed to 1.5 but leaves `Config` unchanged: no `WriteConfig` is issued, and the Settings › Playback row still shows the saved default. Changing the default to `1.25` in Settings leaves the session at `1.5`. With the session untouched, the popover follows the new default. |
| `"Shortcut hints follow rebinding"` | Rebind `Toggle sidebar` to `Ctrl+Shift+S` → `shortcut-hints.toggle-sidebar == "Ctrl+Shift+S"`. |

### 11.4 Fuzzing
Specified in §7.2.2. `ctest` runs `fuzz_config_smoke`, `fuzz_chord_smoke` (replaying corpus and regressions first) and, when `python3` is available, `fuzz_toml_differential`. AFL++ campaigns run outside `ctest`; every crash they find is committed to `tests/fuzz/regressions/` and replayed from then on.

### 11.5 Manual UX QA
- 125% and 200% scale: `SET` dashes are crisp with no seam at any corner. Keycap text is vertically centred.
- Keyboard-only pass: every control is reachable, the focus ring shows only for keyboard focus, and capture works from `Enter`.
- Orca screen reader: crumbs, rows, keycaps ("Control plus B") and `SET` ("Set shortcut for Stop, button") are announced.

---

## 12. Phased Implementation Plan

### Phase 0: Toolchain & reflection utilities (no behaviour change)
1. CMake reflection check + `-freflection` (§9.1). (README already updated to GCC 16+ only.)
2. `include/mpvx/reflect.hpp`: `enum_name`, `enum_from_name`, `enum_cast`.
3. Replace the hand-written `to_slint_*` mappers in [src/main.cpp](../src/main.cpp) with `enum_cast`. All existing tests pass unchanged.

### Phase 1: Config store & persistence (no new UI)
1. `include/mpvx/config.hpp`, `src/config.cpp`: annotations, schema, field table, binder, writer, `parse_config`, `load_config`, `serialize_config`.
2. `src/toml_subset.{hpp,cpp}`: the parser (§7.2.1).
3. Fuzzing (§7.2.2): entry points, built-in driver, seed corpus, generated dictionary, `ctest` smoke targets, differential oracle script, `run-afl.sh`. Install `american-fuzzy-lop`, confirm `afl-g++-fast` works with GCC 16, then run the 24 h campaign.
4. `resolve_xdg_config_dir`; `write_file_atomic` gains `fsync` and symlink handling; T3 `WriteConfig` command.
5. Startup wiring (§9.2). Persist `state.toml` (volume, sidebar, mini corner).
6. Replace hardcoded `5.0` seek / volume steps and the `2500` HUD delay with config values.
7. Start the Quick Settings popover's session values from the saved defaults; popover changes stay session-only (§3.7).
8. `tests/test_config.cpp`.

### Phase 2: Keymap & dispatcher (behaviour identical)
1. `include/mpvx/keymap.hpp`, `src/keymap.cpp`: `Action`, `KeyChord`, `Keymap::defaults()`, compile-time conflict check, `KeyDispatcher`, normalization.
2. Replace the `key-scope` `if` chain with `key-input` (§8.7); add `focus-search()` and `toggle-sidebar()` public functions.
3. `[keybinds]` file section.
4. `tests/test_keymap.cpp`, including "Defaults match legacy key-scope".

### Phase 3: Settings view shell
1. Extract `breadcrumbs.slint` (with overflow) and `settings-pill.slint`; the picker uses the shared breadcrumbs.
2. `SettingsView`, rail, Overview, generic `SettingRow` + controls, search, banners, layering (§5.1), `set_handoff_paused` (§9.4).
3. App Menu entry, `Ctrl+,`, Quick Settings **Defaults in Settings…** link.

### Phase 4: Keybinds page
1. `keycap.slint` (`KeyCap`, `KeyChord`, `UnsetKeyChip` + `keycap-unset.svg`, `CaptureChip`).
2. Flattened list, scroll-spy breadcrumb, filter + search-by-key, capture, conflict strip, reset / undo.
3. Generated App Menu shortcut list and `shortcut-hints` tooltips (§6.8).
4. `tests/test_settings_ui.cpp`.

### Phase 5: Verification
Performance budget (§9.5), fuzzing exit criteria (§7.2.2), manual UX QA (§11.5), then update this document to `AS_BUILT`.

---

## 13. As-Built Verification Checklist (Post-Implementation)

| # | Requirement | Verification | Status | Notes |
| :- | :--- | :--- | :---: | :--- |
| 1 | Single annotated declaration per setting; no duplicated key/label tables | Code review + `"Every field round-trips"` | `[ ]` | |
| 2 | Config never blocks startup; problems reported with `line:col` | `test_config.cpp` grammar diagnostics | `[ ]` | |
| 3 | Atomic, fsync'd, symlink-preserving writes on T3; 1 write per debounce | `"Atomic write keeps symlink"`, `strace` | `[ ]` | |
| 4 | Breadcrumbs on every Settings page, with overflow and `Backspace` up | `"Breadcrumbs reflect location"` | `[ ]` | |
| 5 | Keycaps rendered per key, no `+` glyphs, canonical modifier order | Visual + `"Chord parse/format round-trip"` | `[ ]` | |
| 6 | Unbound actions show the dashed `SET` chip, never null/None/empty | `"Unbound action shows SET chip"` | `[ ]` | |
| 7 | Capture, conflict Replace/Cancel, reset, undo | `"Capture flow"`, `"Conflict strip"` | `[ ]` | |
| 8 | Default keymap reproduces legacy behaviour; conflicting defaults fail the build | `"Defaults match legacy key-scope"`, `static_assert` | `[ ]` | |
| 9 | `resolve` < 50 ns with 0 allocations | Benchmark + allocation counter | `[ ]` | |
| 10 | Settings first frame ≤ 16.7 ms; 0 bytes when closed | `SLINT_DEBUG_PERFORMANCE`, heap profile | `[ ]` | |
| 11 | Tooltips and App Menu follow rebinding | `"Shortcut hints follow rebinding"` | `[ ]` | |
| 12 | Quick Settings popover is session-only and starts from the saved defaults | `"Quick Settings popover is session-only"` | `[ ]` | |
| 13 | Parser is total, linear and canonical; accepted files are valid TOML | `fuzz_*_smoke`, `fuzz_toml_differential`, 24 h AFL++ with 0 crashes / 0 hangs, ≥ 95% parser coverage | `[ ]` | |

---

## 14. Future Work (v2)
1. inotify watcher on T3 for live reload of external edits.
2. Read-only import of `~/.config/mpv/mpv.conf` options as a passthrough section.
3. Mouse / wheel bindings in the same `Keymap` (new `Input` variant of `KeyChord`).
4. Physical-key bindings, once Slint exposes scancodes.
5. Settings localization: `cfg::label` keys go through Slint's `@tr()`.
