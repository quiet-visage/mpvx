# Playlists, Watch Queue & Autoplay — UX & Technical Implementation Specification

> **Document Status:** `ACCEPTED (v1: Queue, End-of-Video HUD, Autoplay, Local Playlists; v2: Google Drive sync, §10)`; v1 (Phases 1a, 1b, 1c) implemented 2026-11-23; 1.1 and v2 open. Revised 2026-11-23 after a review against the code (§11).  
> **Related Specs:** [Main Media Controls UI Spec](main-media-controls-ui-spec.md) · [Mini Player UI Spec](mini-player-ui-spec.md) · [Video Picker UI Spec](video-picker-ui-spec.md) · [Google Drive Spec](https://github.com/quiet-visage/mpvx-plugin-gdrive/blob/main/docs/google-drive-spec.md) · [Configuration UI Spec](configuration-ui-spec.md)  
> **Target Toolchain & Dependencies:** C++26, Slint `1.19.0`, `libmpv` 2.5. No new dependencies: v1 must build with `MPVX_ENABLE_CLOUD=OFF`.

This specification adds three connected features to **mpvx**:

1. **Watch queue.** Playing a video from a list (a folder, a Drive folder, search results, a playlist) builds a queue from that list. Next and Previous move through it.
2. **End-of-video HUD and autoplay.** When a video ends, a small HUD offers *Go to library*, *Play next: \<title\>*, and an **Autoplay** switch. The next video plays automatically only when Autoplay is on.
3. **Playlists.** Named, saved lists of videos, created and added to with as little friction as possible. An *Add to playlist* popover is reachable from the mini player, the full player and every video card, and lists the most recently changed playlist first.

v2 (§10) stores playlists on Google Drive, either instead of locally or with a local backup.

---

## 1. Goals & Non-Goals

### 1.1 Goals
1. **Zero-setup queue.** Playing any video from a list creates a queue; there is no "queue mode" to enable.
2. **Never surprise-play.** The next video starts on its own only when the user has turned Autoplay on.
3. **Two-keystroke add.** Adding the current video to the last-used playlist takes one click (or one key) to open the popover and Enter to confirm.
4. **Playlist creation without a dialog.** A new playlist is named and created inline in the add popover, and the video is added in the same step.
5. **Same rules for local and Drive files.** Queues and playlists mix `gdrive://` URIs and local paths freely.
6. **Library-native playlists.** A playlist opens in the picker like a folder: same cards, thumbnails, progress bars, context menu and keyboard focus.

### 1.2 Non-Goals (v1)
- Shuffle.
- Restoring the queue after mpvx restarts. Continue Watching still resumes the single video.
- Expanding yt-dlp playlist URLs (YouTube playlists) into the queue. A URL is a queue of one.
- Multi-select of cards.
- Sharing or exporting playlists (except through Drive in v2).
- Smart or auto-generated playlists.

### 1.3 Resolved Decisions (2026-11-23)

| # | Question | Decision | Where specified |
| :--- | :--- | :--- | :--- |
| 1 | What happens when a video ends and Autoplay is off? | A minimal **End-of-video HUD**: *Go to library*, *Play next: \<title\>*, and the **Autoplay switch** directly to the right of *Play next*. | §4 |
| 2 | Clicking a video in the middle of a folder: does Previous reach the videos before it? | **Yes.** The queue is the whole list; playback starts at the clicked position. | §3.1, §3.2 |
| 3 | Autoplay: its own toggle, or part of the loop-mode cycle? | **Its own toggle**, separate from loop mode. | §3.4 |
| 4 | Adding a video that is already in the playlist? | **Allowed after confirmation.** A popover says it's a duplicate; the user confirms *Add again* or cancels. | §5.4 |
| 5 | Who owns the queue: mpv's playlist or mpvx? | **mpvx** (`PlaybackQueue`). mpv only ever holds one file, as today (`loadfile … replace`). | §3.6, §7.1 |
| 6 | What does "last active playlist" mean? | The playlist whose **entries** changed most recently (add, remove, reorder). Renames and plays don't count. | §5.1, §5.3 |
| 7 | With Autoplay on, does the next video start instantly? | **Yes, by default** (`autoplay_delay = 0`: no HUD). An optional countdown of 1–10 s, shown on the *Play next* button of the same HUD, can be set in Settings. | §3.4, §4.3, §7.7 |
| 8 | Does *Go to library* close the finished video? | **No.** It stays loaded in the mini player, paused on its last frame. | §4.3 |
| 9 | Does Previous restart the current video when it's a few seconds in? | **No.** Previous always goes to the previous entry; it restarts only at the first entry. | §3.2 |
| 10 | Default keys for Add / Quick add? | `P` / `Shift+P`. | §6 |
| 11 | Can the user see and edit the queue? | **Yes:** an *Up Next* popover in the player and the mini tile lists it, jumps to an entry and removes entries; cards gain *Play next* / *Add to queue*. | §3.9 |
| 12 | Do videos added to the queue by hand survive playing something new from the library? | **No.** The replace rule (#2) stands: a new list replaces the whole queue, hand-added videos included. The *Add to queue* toast says "Added to queue" and nothing more. | §3.9.3 |

---

## 2. Concepts

| Term | Meaning |
| :--- | :--- |
| **Queue** | The temporary, ordered list of videos the player moves through, plus the current position. One per session. Replaced whenever a video is played from a new list. |
| **Queue source** | The list the queue was built from: a folder grid, a shelf, search results, a playlist, or a lone file/URL. |
| **Playlist** | A named, saved, ordered list of entries. Survives restarts. |
| **Entry** | One item in a playlist. Identified by its own entry ID; points to a video by **media key** and keeps a copy of its title, duration and size for display. |
| **Media key** | `LibraryService::history_key_for(path)`: `gdrive:<fileId>` for Drive files (stable across renames and moves), the absolute path for local files, the URL for URLs. Watch history already uses it. |
| **Last active** | A playlist's `changed_at`: the last time its entries changed. |

---

## 3. Watch Queue

### 3.1 Building the queue

The queue is a **snapshot** taken when playback starts. Later rescans, sort changes or new files don't modify it.

| Where the user starts playback | Queue contents | Start position |
| :--- | :--- | :--- |
| Folder grid (local or Drive folder) | Every video in that grid, in the **order shown** (current sort). | The clicked video. |
| Folder shelf on Home | Everything the shelf covers: the same recursive walk the shelf uses (`walk(folder, kShelfTraversalBudget)`), in shelf order, not just the `kShelfPreviewCap` previews shown. Resolved asynchronously (§3.1.1). | The clicked video. |
| Continue Watching shelf / view | **Only the clicked video plus the rest of its own folder** (non-recursive), in name order. Continue Watching mixes unrelated videos, so it is never itself a queue. Resolved asynchronously. | The clicked video. |
| Recent view | Same rule as Continue Watching. | The clicked video. |
| Hero / Up Next | Same rule as Continue Watching. | The hero video. |
| Any of the above with a search query | Search is a filter on the current view, not a separate list ([src/library.cpp](../src/library.cpp), video-picker spec §8.5). The grid's queue is its list **with the same filter applied**, in the order shown (best match first). Source kind `Search`, so *Save queue as playlist* suggests `Search: <query>`. A shelf in a search view is a folder whose name matched, shown whole, so its queue is that folder's (source kind `Shelf`, no filter). | The clicked video. |
| Playlist view (§5.6) | The playlist's entries, in playlist order (duplicates included). | The clicked entry. |
| *Open file…* dialog (local) | The selected file's folder: its videos in natural name order. | The selected file. |
| Pasted Drive file link | Its parent folder's videos, if that folder is in the Drive index; otherwise just the file. | The file. |
| URL (yt-dlp) | Just that URL. | — |

"Videos" means whatever the library's scanners already treat as videos in that folder (`LocalSource` / `DriveSource`), so the queue matches the cards.

**Sort ties.** The card title of an episode is its show name, so a show's episodes all tie under Name sort. Every list (grid, shelf, queue resolution) breaks ties by episode code, then file name, both in natural order (`ep2` before `ep10`), so the order is stable and Next follows the episodes. Queue titles add the episode code to the show name (`Frieren · S01E06`), so *Play next* names the episode.

#### 3.1.1 Asynchronous resolution

Some queues aren't in the snapshot the picker holds: shelves are capped at `kShelfPreviewCap` **inside** `LibraryViewSnapshot` (the full walk result is discarded), and Continue Watching, Recent, the hero and *Open file…* need a listing of the clicked file's folder. Listing a large local folder or walking 500 entries must not delay playback, so:

1. `start_playback` runs at once with a **provisional queue of one** (the clicked video) and a new queue generation number.
2. The library worker builds the full list (`LibraryService::resolve_queue`, §7.6) and posts it to the GUI thread.
3. If the queue generation is unchanged (the user hasn't played something else), the list replaces the provisional queue with `pos` set to the clicked video's index. The clicked video is matched by playback path; if it's missing from the list (renamed meanwhile), the queue stays at one.
4. Until then `has-next` is false and `has-prev` behaves as at `pos == 0`. If the video ends before resolution (very short clips), the HUD shows its end-of-queue form and switches to the normal form when the list arrives.

The folder grid, search results and playlist views already hold their full list and build the queue synchronously.

### 3.2 Navigation

- **Next** (button, `Action::Next`): plays `queue[pos + 1]`. Disabled at the end of the queue, unless loop mode is *Playlist* (§3.5), where it wraps to `queue[0]`.
- **Previous** (button, `Action::Previous`): plays `queue[pos - 1]`, including videos **before** the one the user originally clicked. At `pos == 0` it seeks the current video to 0:00, so the button is **enabled whenever a file is loaded** (`has-prev` only changes its tooltip, below). Loop queue doesn't make Previous wrap backwards.
- Next and Previous **always** work by hand, whatever the Autoplay setting.
- Moving to another entry goes through the existing `start_playback(target, resume=true)` path, so resume positions, progress saving and Drive error handling are unchanged.
- The Next button's tooltip reads `Next: <title>`; Previous reads `Previous: <title>`, or `Restart` at `pos == 0`.
- The existing `Player::playlist_prev()` rule (restart if more than 3 s in) applies only to URLs mpv expanded itself (§3.6); it isn't used for the queue (§1.3 #9).
- Videos already watched are **not** skipped. The user is moving on purpose.

### 3.3 Detecting the end of a video

mpv runs with `keep-open=yes` ([src/player.cpp](../src/player.cpp)). At the end of a file it does **not** unload: it pauses on the last frame and sets `eof-reached`, which `Player` already observes.

- New callback `PlayerCallbacks::on_eof_reached()` fires on the rising edge of **`eof-reached` and `pause` both true** while a file is loaded. mpv sets `eof-reached` when the demuxer runs out, while up to ~0.2 s of buffered audio still plays; `keep-open` pauses at the real end. Reporting on `eof-reached` alone would show the HUD early (found while testing). A user pause inside that last fraction of a second also counts as the end; accepted.
- It does **not** fire when the user seeks past the end and back, after the end has already been reported for this file; it re-arms when `eof-reached` falls (a seek back, `play()` restarting, a new file).
- Loop mode *File* and an active A/B loop never reach EOF, so they never show the HUD.
- **Edge detection uses the observed property, not `eof_reached_`.** `eof_reached_` is also cleared without an mpv event (`load_file`, `play`, `START_FILE`, `FILE_LOADED`, `END_FILE`, idle). A separate event-thread flag `eof_notified_` is set when the callback fires and cleared when mpv reports `eof-reached = false` or on `START_FILE`.
- **Superseded files don't report.** The callback is skipped when `!file_loaded_` or `load_requests_ != started_request_` (a newer `load_file` is pending), the same guard `END_FILE` uses.
- **Threading:** like every `PlayerCallbacks` member, it runs on the mpv event thread. `main.cpp` posts it to the GUI thread with `slint::invoke_from_event_loop` before touching `PlaybackQueue` or the UI.

Because the file stays loaded, there is no idle gap between videos: the mini player's "close on real idleness" rule ([Mini Player Spec §8](mini-player-ui-spec.md)) is never triggered by autoplay.

### 3.4 Autoplay

- **One boolean**, `playback.autoplay` in config (§7.7), default **off**. Toggling it anywhere writes config, so it is remembered across launches and also appears on the Settings → Playback page.
- **Where the toggle lives:**
  1. **End-of-video HUD**, directly right of *Play next* (§4).
  2. **Controls bar**, row 1, right-hand cluster, left of the loop-mode button: a compact switch labelled `Autoplay` ([§7.5](#75-slint-ui)).
  3. Keybinding `Action::ToggleAutoplay` (unbound by default). Shows a toast through the existing `show_notice` path: `Autoplay on` / `Autoplay off`.
- **On EOF:**
  - Autoplay **off**: show the End-of-video HUD (§4) and wait.
  - Autoplay **on**, `playback.autoplay_delay > 0`: show the same HUD with the *Play next* button running a countdown; when it reaches zero, play the next video.
  - Autoplay **on**, `autoplay_delay == 0`: play the next video immediately; no HUD.
- Turning the switch **off during a countdown** cancels it; the HUD stays.
- Turning the switch **on while the HUD is up** (Autoplay was off) plays the next video right away, or starts the countdown from the full delay when one is set.
- If there's no next video, Autoplay has nothing to do: the HUD shows its end-of-queue form (§4.2).

### 3.5 Interaction with loop modes

The existing loop cycle (`Off → File → Playlist`) stays as it is. In terms of the queue:

| Loop mode | Effect |
| :--- | :--- |
| Off | Normal. At the end of the queue: end-of-queue HUD. |
| File | mpv loops the file; EOF never happens; queue and Autoplay are idle. |
| Playlist | Re-labelled **"Loop queue"** in the UI. Next wraps from the last entry to the first, so the HUD and Autoplay always have a next video. A queue of one wraps to itself (Autoplay then replays the file). |

**Required `Player` change.** Today `set_loop_mode(Playlist)` sets mpv's `loop-playlist=inf`. With one file in mpv's playlist, that makes mpv reload the same file at its end: EOF never happens, and *Loop queue* behaves like *Loop file*. So `Player` writes `loop-playlist=inf` only while mpv's `playlist-count > 1` (a URL mpv expanded itself) and `no` otherwise, re-evaluating when `playlist-count` changes (newly observed). `loop_mode()` still reports `Playlist`; the wrap for mpvx queues is done by `PlaybackQueue::advance(wrap=true)`.

### 3.6 Why mpvx owns the queue, not mpv

- Each Drive file opens its own `gdrive://` stream; a 200-file mpv playlist would mean 200 entries mpv may touch (and opens Drive streams if `prefetch-playlist` were ever enabled).
- Resume positions, progress saving, Drive error messages and the "opening" state are all per file and already built around `start_playback` / `loadfile replace`.
- `keep-open=yes` only holds on the **last** mpv playlist entry; with a multi-entry mpv playlist, mpv would advance by itself, bypassing the Autoplay switch.

`Player::playlist_next()` / `playlist_prev()` stay for yt-dlp URLs that mpv itself expands, but the Next/Previous buttons and actions are rewired to the queue (§7.4).

### 3.7 Mini player

- When a video ends **in the mini player**:
  - Autoplay **on**: the next video plays in the tile (immediately by default). If a countdown is set, it isn't shown in the tile (too small); the progress line pulses instead (`Theme.progress-fill` at 40 % ↔ 100 % opacity, 1 s period).
  - Autoplay **off**: the tile stays paused on the last frame (as today). Expanding it shows the End-of-video HUD.
- The pill (minimized tile) never autoplays: it is paused by definition.
- **Advancing stays on the current surface.** `start_playback` today calls `mini->leave_for_load()` and sets `AppViewMode::Player`: loading a file from the tile expands it ([Mini Player Spec §3.3](mini-player-ui-spec.md)). That is right for a click in the library, wrong for autoplay. Queue moves (autoplay, *Play next*, Next/Previous from the mini player's keys) pass `keep_surface = true` (§7.4), which skips both calls and the HUD reset; the tile keeps its geometry and crossfades to the new first frame.

### 3.8 Edge cases

| Situation | Behaviour |
| :--- | :--- |
| The next video fails to open (Drive error, file deleted) | The existing error toast appears; mpvx falls back to the library as today ([main.cpp](../src/main.cpp) `on_error`). It does **not** skip ahead automatically, which could chain through failures. |
| A queue entry's Drive account is disconnected | The entry is shown and opened normally; the Drive layer's message explains it. |
| The user plays a different video from the library mid-queue | A new queue replaces the old one. |
| The user plays a video via *Open URL* mid-queue | New queue of one. |
| The current file is a yt-dlp URL that mpv expands into several entries | mpv's own playlist handles it; the mpvx queue treats the URL as one entry. |
| A playlist being played is edited | The queue is a snapshot and doesn't change; the edit applies next time it's played. |
| The next entry is the same file (duplicate in a playlist) | Played again from the start: it was just watched to the end, so no resume position applies. |
| The user presses Next twice quickly | Each press moves `pos` at once and calls `start_playback`; the second `loadfile replace` supersedes the first (existing `load_requests_` guard). No debounce. |
| Queue resolution (§3.1.1) fails or the folder is gone | The provisional queue of one stays; no toast. |

### 3.9 Up Next popover (queue management)

The queue is otherwise invisible: `IconButton` tooltips are accessible labels only, and the End-of-video HUD appears only at the end. *Up Next* shows the whole queue and lets the user steer it.

#### 3.9.1 Opening it

| Where | Control |
| :--- | :--- |
| Full player, controls bar | New `list-ordered` button in row 1's right cluster, left of the Add-to-playlist button. Active (raised) while the popover is open. |
| Mini player tile | New `list-ordered` button in the top-right group: `[≡] [≡+] [⤢] [✕]` (the chip widens to four buttons; the 280 px minimum tile fits them). Hover-only like the others. |
| Keyboard | `Action::ShowQueue` (`Q`, Player) and `Action::MiniShowQueue` (`Q`, Mini). Pressing it again closes the popover. |

It is a popover (`ActivePopover.Queue`), registered with the popover coordinator like the others; it opens above the controls bar's button, or beside the tile (above it at a bottom corner, below it at a top corner).

#### 3.9.2 Layout

```
┌ UP NEXT ─────────────────────── Anime · 12 videos ┐
│   Episode 01                                       │  earlier entries, dimmed (opacity 0.55)
│   Episode 02                                       │
│ ▶ Episode 03                       Playing         │  current: raised row, play glyph
│   Episode 04                              ✕        │  ✕ on hover / keyboard focus
│   Episode 05                              ✕        │
│   …                                                │
├────────────────────────────────────────────────────┤
│ ↻ Loop queue is on                                 │  only in loop-queue mode
│ Save queue as playlist…                            │
└────────────────────────────────────────────────────┘
```

- **Header:** `UP NEXT`, and on the right the queue source's name and length (`Anime · 12 videos`; `Search: lec · 4 videos`; a lone file or URL shows just `1 video`).
- **Rows:** every queue entry in order, 32 px each, at most 10 visible, then the list scrolls. On open the current row is scrolled into view.
  - Earlier entries are dimmed (Previous still reaches them; they are not removed).
  - The current entry is raised, with a play glyph and the label `Playing`. It has no ✕.
  - Other rows show ✕ (remove) on hover.
- **Provisional queue** (§3.1.1, folder still being listed): the rows so far plus a muted `Loading folder…` row, replaced when the list arrives.
- **Footer:** `Loop queue is on` (when it is) and `Save queue as playlist…`, which switches the popover to the save form of §5.8.
- Width 360 px. Light/dark tokens as the other popovers (it opens over video, but on its own glass surface).

#### 3.9.3 Behaviour

| Input | Action |
| :--- | :--- |
| Click a row (not current) | Jump: that entry becomes current and plays on the current surface, exactly like Next (resume rules apply; the mini tile stays a tile). The popover stays open, so several entries can be skimmed. |
| Click the current row | Nothing (it is playing). |
| ✕ on a row | Removes that entry from the queue. Never the current one. No Undo toast: it is the temporary queue, and the video is still in the library. |
| `Up` / `Down` | Move a keyboard highlight over the rows (starts at the current entry). |
| `Enter` | Jump to the highlighted entry. |
| `Delete` / `Backspace` | Remove the highlighted entry (not the current one). |
| `Esc`, `Q`, click outside | Close. |

**Card context menu** (library, playlist views; right-click and `Shift+F10`):

- `Play next`: inserts the card's video right after the current entry. Toast `Playing next: <title>`.
- `Add to queue`: appends it at the end. Toast `Added to queue`.
- Both allow duplicates (a queue may hold a video twice). Neither starts playback if something is loaded.
- With nothing loaded (empty queue), both simply play the video, as a click would (§3.1).

**Rules:**

- **Replace rule (§1.3 #12).** Playing from a new list (a card click, *Open file…*, a URL…) replaces the whole queue, hand-added entries included. Next, Previous, Autoplay and jumps never replace it.
- **Editing a provisional queue** (§3.1.1) cancels its pending folder listing: the user has started shaping the queue, so the list that arrives later is dropped rather than merged. Listings usually finish in milliseconds, so this is rare.
- **Guardrail:** inserts beyond `kMaxQueueItems` are refused (toast `The queue is full`).
- Editing keeps the current entry and position consistent: removing an earlier entry shifts the position down; inserting after the current entry doesn't move it.
- The End-of-video HUD and the Next button follow the edited queue at once (*Play next: \<title\>* names the new next entry).

#### 3.9.4 Technical

- `PlaybackQueue` gains `jump_to(index)`, `insert_next(item)`, `append(item)` and `remove_at(index)` (refuses the current index), each returning whether it applied; any of them clears `provisional()`.
- `QueueController` (new, `src/app/queue_controller.{hpp,cpp}`), GUI-thread only: publishes the popover rows (`QueueRow { title, current, past }`), header and loading state; handles jump, remove, the keyboard highlight and the context-menu actions; hooks into `main.cpp` for playing an entry on the current surface, starting playback when the queue is empty, toasts, and opening the save form.
- `main.cpp`'s `sync_queue_ui` (which already refreshes Next/Previous and the HUD) also refreshes the open popover.
- Slint: `ui/components/queue-popover.slint` (`UpNextPopover`), `ActivePopover.Queue`, `QueueRow`; `MainWindow` properties `queue-rows`, `queue-highlight`, `queue-header`, `queue-loading`, `queue-loop`; callbacks `queue-popover-requested()`, `queue-jump(int)`, `queue-remove(int)`, `queue-move(int)`, `queue-save-requested()`, and `picker-queue-action(path, "next" | "append")`.
- New icon: Lucide `list-ordered.svg`.

---

## 4. End-of-Video HUD

### 4.1 Layout

Centered over the video, on a `GlassSurface` card ([Glass Visual Language Spec](glass-visual-language-ui-spec.md)). The rest of the player is dimmed by `Theme.media-scrim` (`#00000066`, the token the cloud modals use).

```
                    Video ended
┌──────────────────┐ ┌───────────────────────────────────┐ ┌─────────────────┐
│ ⌂  Go to library │ │ ⏭  Play next: Episode 06 — Th…  │ │ Autoplay  ( ●) │
└──────────────────┘ └───────────────────────────────────┘ └─────────────────┘
```

- **Caption:** `Video ended`, `Theme.text-secondary`, 13 px.
- **Go to library:** secondary button, Lucide `house` icon. Enters the picker (`mini->enter_picker()`).
- **Play next:** primary button, Lucide `skip-forward` icon, label `Play next: <title>`, max width 360 px, title elided at the end. The full title is the tooltip and the accessible label.
- **Autoplay switch:** the existing settings `ToggleSwitch` component, immediately right of *Play next* (8 px gap), bound to `playback.autoplay`. `ToggleSwitch.label` is only the accessible label, so the visible `Autoplay` text is a sibling `Text`; the whole chip (text + switch) is one click target. This is the `AutoplaySwitch` component of §7.5, reused here.
- **Countdown (Autoplay on, only when `autoplay_delay > 0`):** the *Play next* button's background fills left → right over `autoplay_delay` seconds (`Theme.accent` at 25 % alpha), and the label becomes `Playing next in 4 s: <title>`.
- Width 560–720 px. The window's minimum width is 640 px (`MainWindow.min-width`), so there is no stacked layout; the *Play next* label elides instead.

### 4.2 End-of-queue form

When there is no next video (and loop mode isn't *Loop queue*):

```
                 You've reached the end
┌──────────────────┐ ┌──────────────┐
│ ⌂  Go to library │ │ ↺  Replay    │
└──────────────────┘ └──────────────┘
```

No Autoplay switch: it would do nothing here.

### 4.3 Behaviour

| Input | Action |
| :--- | :--- |
| Click *Go to library* | Picker; the video stays loaded (shows in the mini player, paused on its last frame). |
| Click *Play next* | Plays the next queue entry now (also skips a running countdown). |
| Click *Replay* | Seek to 0 and play. |
| Toggle *Autoplay* | §3.4. |
| `Enter` / `Space` | Activate the HUD's primary button: *Play next*, or *Replay* in the end-of-queue form. `MainWindow`'s key scope takes these keys before `KeyController` while the HUD is visible, so `Space` doesn't reach `PlayPause`. The HUD takes no keyboard focus of its own; its buttons are reachable through their accessible actions. |
| `Esc` | Dismisses the HUD; the player stays paused on the last frame. Doesn't leave the player. In `KeyController`'s layered `Action::Back` this is a new layer: open popover → **End HUD** → fullscreen → library. |
| `Space` after the HUD is dismissed | `PlayPause`; `Player::play()` at EOF already seeks to 0 first, so this is a replay. |
| `Action::Next` / `Action::Previous` | Work as usual (§3.2); the HUD closes. |
| Seek bar click / seek keys | Dismisses the HUD; seeking leaves EOF and re-arms detection (§3.3). |
| Pointer activity | The HUD stays put; the normal controls HUD also shows. The End-of-video HUD does **not** auto-hide, and the pointer isn't hidden while it's visible (the HUD auto-hide state machine, [Main Media Controls Spec §6.1](main-media-controls-ui-spec.md), treats it like an open popover). |

- **Motion:** fade + 8 px rise, 180 ms `ease-out`; dismissal fade 120 ms. No motion when the system asks for reduced motion.
- **Accessibility:** card `accessible-role: group`, label `Video ended`. The countdown updates its accessible label once per second.
- **Not shown** in the mini player (§3.7) or when Autoplay is on with `autoplay_delay == 0` (the default).

---

## 5. Playlists

### 5.1 Data model

```cpp
struct PlaylistEntry {
    std::string id;          // random 128-bit hex; stable across moves and edits
    std::string key;         // media key (§2)
    std::string path;        // playback path/URI at the time it was added (gdrive://… or absolute path or URL)
    std::string title;       // copy for display when the file is unavailable
    double duration_sec = 0;
    uint64_t size = 0;       // local re-matching (§5.7); 0 if unknown
    int64_t added_at = 0;    // unix ms
};

struct Playlist {
    std::string id;          // random 128-bit hex
    std::string name;
    int64_t created_at = 0;
    int64_t changed_at = 0;  // entries changed: the "last active" order (§1.3 #6)
    std::vector<PlaylistEntry> entries;
};
```

### 5.2 Storage

- One file per playlist: `$XDG_DATA_HOME/mpvx/playlists/<id>.tsv` (default `~/.local/share/mpvx/playlists/`). Playlists are user data, not state or cache, so they live under `XDG_DATA_HOME`. A `resolve_xdg_data_dir()` helper is added next to the existing `resolve_xdg_*_dir()` functions in [include/mpvx/library.hpp](../include/mpvx/library.hpp).
- **Format:** TSV, using the existing `escape_tsv_field` escaping from watch-history.tsv. No JSON, so it builds without the cloud module (glaze).

```
mpvx-playlist	1
id	3f2a…
name	Anime rewatch
created	1795400000000
changed	1795486400000
entry	9c1e…	1795400000000	gdrive:1AbC…	gdrive://acct/file/1AbC…	Episode 01	1420.5	734003200
entry	77d0…	1795400100000	/home/u/Videos/ep02.mkv	/home/u/Videos/ep02.mkv	Episode 02	1418.0	731000000
```

- Written atomically (temp file + rename, as `write_mpxt_thumbnail_atomic` does), on a background thread, coalesced to at most once per 500 ms per playlist. `PlaylistStore`'s destructor **flushes pending writes** before joining the writer, so a quit right after an add isn't lost.
- `size` comes from `ScannedVideoItem::file_size` when the video is in the library snapshot, else a `stat` for local files; Drive entries keep 0 (they never need re-matching).
- Two mpvx processes editing the same playlist is not supported in v1: the last write wins.
- Unknown line types are kept and written back unchanged (forward compatibility with v2 fields, §10.4).
- A file that fails to parse is renamed to `<id>.tsv.broken` and a toast says the playlist couldn't be read. It's never silently deleted.

### 5.3 Add-to-playlist popover

```
┌ Add to playlist ─────────────────────────┐
│ [ New playlist…                    ]  ↵  │   inline field; placeholder = suggested name
├──────────────────────────────────────────┤
│ ▸ Anime rewatch            12 videos  ✓  │   preselected (most recently changed)
│   Lectures                  4 videos     │
│   Watch later              31 videos  ✓  │   ✓ = already contains this video
└──────────────────────────────────────────┘

After typing "lec":
┌ Add to playlist ─────────────────────────┐
│ [ lec                              ]  ↵  │
├──────────────────────────────────────────┤
│ ▸ Lectures                  4 videos     │   first match selected
│   ＋ Create "lec"                         │   always last while the text matches no name exactly
└──────────────────────────────────────────┘
```

- **Order:** by `changed_at`, newest first. The first row is **preselected**, so `Enter` adds to the last active playlist straight away.
- **Focus model:** keyboard focus always stays in the *New playlist…* field; the selection is a highlight moved by `Up` / `Down` over the rows (it doesn't move focus). So typing never needs a click first.
- **Typing** filters the list (case-insensitive substring on the name) and moves the selection to the first match. While the text matches no name exactly, a `＋ Create "<text>"` row is shown last; it is selected when nothing else matches.
  - `Enter`: acts on the selected row: add to that playlist, or create a playlist with that name and add the video to it (one step, no dialog).
  - `Enter` with an empty field: the preselected row is still selected, so it **adds to the last active playlist**. Creating with the **suggested name** (the video's folder name, else its title; `"<name> 2"` if taken) happens when there are no playlists yet, or by clicking ↵ with an empty field. The suggested name is the field's placeholder.
  - Names are trimmed; an empty or whitespace-only name never creates. Names need not be unique, but the *Create* row matches existing names case-insensitively, so an accidental near-duplicate needs a different spelling.
- **Click** a row: add to that playlist. Click ↵ on the field: create + add.
- **Counts:** `1 video`, `N videos`.
- ✓ marks playlists that already contain the video (by media key). Selecting one opens the duplicate confirmation (§5.4).
- After adding, the popover closes and a toast confirms: `Added to Anime rewatch · Undo` (5 s). *Undo* removes exactly that entry (by entry ID). This uses the shared app toast through a new public `SettingsController::show_action_toast(text, action, on_action, duration)` ([src/app/settings_controller.cpp](../src/app/settings_controller.cpp)); `MainWindow.toast-duration-ms` replaces the fixed 6 s timer (0 keeps 6 s). A newer toast replaces it and drops its action.
- **Empty state:** no playlists yet. Only the field is shown, with helper text `Name your first playlist`.
- **Max height** 8 rows, then scrolls. Width 320 px.
- Built on `PopoverSurface`; registered as `ActivePopover.AddToPlaylist` so the existing popover coordinator handles dismissal ([Main Media Controls Spec §6.3](main-media-controls-ui-spec.md)). It's instantiated at `MainWindow` level (not inside `MediaControls`), because it must also open over the picker from the mini tile and from a card's context menu.
- **Subject:** the popover remembers which video it was opened for (`playlist-popover-path`). Autoplay moving to the next video while it's open doesn't change what gets added.
- While it is open from the mini tile, the tile's hover chrome stays visible (as for the context menu today), so the anchor doesn't vanish.

### 5.4 Duplicate confirmation

When the chosen playlist already contains the video's media key, the add popover is replaced (same anchor, same surface) by:

```
┌──────────────────────────────────────────┐
│ Already in "Anime rewatch"               │
│ Add "Episode 06" again?                  │
│                     [ Cancel ] [Add again]│
└──────────────────────────────────────────┘
```

- Default focus: **Cancel**. `Enter` = Cancel, `Esc` = Cancel (back to the list); the user must pick *Add again* deliberately.
- *Add again* appends a new entry (new entry ID), then the normal toast with Undo.
- The same confirmation applies to **Quick add** (§5.5): the popover opens directly in this state, anchored to the current surface's `list-plus` button (controls bar, or the mini tile, whose chrome is shown for it). `Cancel` there closes the popover instead of returning to a list.
- **Save queue as playlist** never triggers it (§5.8).

### 5.5 Entry points

| Where | Control | Notes |
| :--- | :--- | :--- |
| Mini player tile | New `list-plus` button in the top-right group, left of ⤢: `[≡+] [⤢] [✕]`. Hover-only like the others; the frosted chip behind the group widens from 2 to 3 buttons (`3 × 34 px + 8 px`). | Opens the popover anchored to the button (popover flips inward near window edges). Playback continues. Not shown on the pill. |
| Full player, controls bar | `list-plus` button in row 1, right cluster, next to the Autoplay switch. | Anchored above the button. |
| Video card context menu (right-click, `Shift+F10`) | `Add to playlist…` item. | Adds that card's video, not the playing one. |
| Keyboard | `Action::AddToPlaylist` / `MiniAddToPlaylist` (default `P`, §6). | Opens the popover for the playing video. |
| Keyboard | `Action::QuickAddToPlaylist` / `MiniQuickAddToPlaylist` (default `Shift+P`). | Adds to the last active playlist without the popover (duplicate confirmation still applies). If there are no playlists yet, opens the popover. |

### 5.6 Browsing and editing playlists

- **Sidebar:** a `Playlists` section below the library roots, sorted by `changed_at`. Each row: name and count. A `+` in the section header creates an empty playlist with an inline name field.
- **Playlist view:** `LibraryNavKind::Playlist` with the playlist ID as the "folder". The library builds a snapshot from the entries instead of scanning a directory, so cards, thumbnails, progress and the context menu work unchanged; the hero isn't shown (it is Home-only already, `choose_hero`). Sort is fixed to playlist order (the sort control is hidden). The breadcrumb is `Playlists › <name>`; `Backspace` returns to Home.
- **Card identity:** a playlist can hold the same video twice, so `VideoEntry.id` (the thumbnail id) is no longer unique there. `VideoEntry` and `ScannedVideoItem` gain `entry-id` / `entry_id` (empty outside playlist views); keyboard focus, the context menu's target and the editing actions key on it in playlist views. Thumbnail updates still match by cache key, so duplicates share one thumbnail.
- **Unavailable entries** (local file missing, Drive file trashed/inaccessible): shown with the stored title and duration, greyed (`opacity: 0.45`), badge `Unavailable`. Clicking shows the reason instead of playing. The queue skips them when built from the playlist; clicking an available entry after some skipped ones still starts at that entry.
- **Empty playlist:** the grid's empty state reads `This playlist is empty` with the hint `Press P while watching to add videos`, showing the user's actual binding.
- **Editing, from the card context menu in a playlist view:**
  - `Remove from playlist` (toast with Undo).
  - `Move up` / `Move down`, `Move to top`.
  - Drag-and-drop reordering in the grid is a v1.1 item.
- **Playlist actions** (buttons beside the breadcrumbs in the playlist view, also in its empty state): `Play`, `Rename` (inline), `Delete…` (inline two-step confirm, then a toast with *Undo*; deleted files move to `playlists/.trash/` and are purged at startup after 30 days). Deleting the playlist being viewed returns to Home. A context menu on the sidebar row is a v1.1 item.
- Removing and reordering update `changed_at`; renaming doesn't (§1.3 #6).

### 5.7 Re-matching local files

When a local entry's path no longer exists, mpvx looks for a file with the same **file name and size** within the library roots (using the library's existing scan results, no extra disk walk). On a unique match, the entry's `path`/`key` are updated silently and saved. Drive entries never need this: the file ID is stable.

### 5.8 Save queue as playlist

- The *Up Next* popover's footer: `Save queue as playlist…` (§3.9.2). It replaces the right-click on Next of the first build, which nobody would find.
- Opens the same inline-name popover (§5.3 field only), suggested name = the queue source's name (folder name, playlist name + " (copy)", or `Search: <query>`).
- Creates the playlist with every queue entry in order. Duplicate confirmation doesn't apply: it's a new playlist.

---

## 6. Keyboard Summary

| Action (new unless noted) | Default | Context | Group |
| :--- | :--- | :--- | :--- |
| `Next` (existing, rewired) | — | Player | Playback |
| `Previous` (existing, rewired) | — | Player | Playback |
| `ToggleAutoplay` | — | Global | Playback |
| `AddToPlaylist` | `P` | Player | Playlists |
| `QuickAddToPlaylist` | `Shift+P` | Player | Playlists |
| `MiniAddToPlaylist` | `P` | Mini | Playlists |
| `MiniQuickAddToPlaylist` | `Shift+P` | Mini | Playlists |
| `ShowQueue` | `Q` | Player | Playback |
| `MiniShowQueue` | `Q` | Mini | Mini Player |

New actions are added to `enum class Action` in [include/mpvx/keymap.hpp](../include/mpvx/keymap.hpp), and a new `Group::Playlists` to `enum class Group`, so they appear on the Keybinds settings page automatically.

- **One context per action.** Each `Action` carries exactly one `Ctx`, so "Player and Mini" means two actions, as with `PlayPause` / `MiniPlayPause`. `ToggleAutoplay` is a setting rather than a player command, so it is `Global`, which also makes it work from the library.
- **Conflicts:** `P` / `Shift+P` are unbound in every context today. `Ctx::Mini` overlaps `Ctx::Picker` (`contexts_overlap`), so a future Picker binding on `P` would conflict with `MiniAddToPlaylist`; the Keybinds page already reports that.
- Text fields (picker search, the popover's own field) consume printable keys before `KeyController`, so typing `p` in them doesn't open the popover.

---

## 7. Technical Implementation

### 7.1 `PlaybackQueue` (new, `include/mpvx/queue.hpp`, `src/queue.cpp`)

GUI-thread only; no locks.

```cpp
struct QueueItem {
    std::string path;    // playback path / gdrive:// URI / URL
    std::string title;   // display title (library title, else file name)
};

enum class QueueSourceKind : uint8_t { Folder, Shelf, Search, Playlist, LoneFile, Url };

struct QueueSource {
    QueueSourceKind kind{QueueSourceKind::LoneFile};
    std::string id;      // folder path/URI, playlist id, or search query
    std::string name;    // for "Save queue as playlist"
};

class PlaybackQueue {
public:
    // Returns the new generation; resolve() ignores lists for an older one (§3.1.1).
    uint64_t replace(QueueSource src, std::vector<QueueItem> items, std::size_t start);
    // Replaces a provisional queue with the resolved list, if `generation` is still current and
    // the current item's path is found in `items`. Returns whether it applied.
    bool resolve(uint64_t generation, std::vector<QueueItem> items);
    [[nodiscard]] uint64_t generation() const;
    [[nodiscard]] const QueueItem* current() const;
    [[nodiscard]] const QueueItem* peek_next(bool wrap) const;
    [[nodiscard]] const QueueItem* peek_prev() const;
    const QueueItem* advance(bool wrap);   // moves pos, returns the new current
    const QueueItem* back();
    [[nodiscard]] std::size_t position() const;
    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] const QueueSource& source() const;
    [[nodiscard]] std::span<const QueueItem> items() const;
};
```

Unit-testable without mpv or Slint.

### 7.2 `PlaylistStore` (new, `include/mpvx/playlists.hpp`, `src/playlists.cpp`)

```cpp
class PlaylistStore {
public:
    explicit PlaylistStore(std::filesystem::path dir);  // loads every <id>.tsv
    [[nodiscard]] std::vector<PlaylistSummary> list_by_changed() const;  // id, name, count, changed_at
    [[nodiscard]] std::optional<Playlist> get(std::string_view id) const;
    [[nodiscard]] std::vector<std::string> containing(std::string_view media_key) const;  // for ✓ marks
    std::string create(std::string name);                                  // returns id
    std::string add(std::string_view playlist_id, PlaylistEntry e);        // returns entry id
    void remove_entry(std::string_view playlist_id, std::string_view entry_id);
    void move_entry(std::string_view playlist_id, std::string_view entry_id, std::size_t to);
    void rename(std::string_view playlist_id, std::string name);
    void remove(std::string_view playlist_id);                             // to .trash/
    void set_on_changed(std::function<void()> fn);
};
// Pure functions (fuzzed):
[[nodiscard]] std::string serialize_playlist(const Playlist&);
[[nodiscard]] std::expected<Playlist, std::string> parse_playlist(std::string_view);
```

- In-memory state behind one mutex; disk writes go to a writer thread (coalesced, §5.2). `on_changed` is posted to the GUI thread via `slint::invoke_from_event_loop`.
- Playlist IDs and entry IDs: 128 random bits, hex.

### 7.3 `Player` changes

- `PlayerCallbacks::on_eof_reached` (`include/mpvx/events.hpp`), fired from the existing `eof-reached` property handler on the rising edge, with the re-arm, superseded-file and threading rules of §3.3.
- `set_loop_mode(Playlist)` writes `loop-playlist` only while `playlist-count > 1`; `playlist-count` becomes an observed property (§3.5).

### 7.4 `main.cpp` wiring

- `start_playback(target, resume)` becomes `start_playback(target, StartOptions)`:

  ```cpp
  struct StartOptions {
      bool resume = true;
      std::optional<QueueRequest> queue;  // source, items, start index; nullopt = keep the queue
      bool keep_surface = false;          // queue moves: don't expand the mini tile or reset the HUD (§3.7)
  };
  ```

  Library clicks, *Open file…*, *Open URL*, Drive links and the command-line argument pass a `QueueRequest` (a lone file/URL is a queue of one). Next/Previous/autoplay pass none and set `keep_surface`.
- The picker's `video-clicked(path, resume)` callback gains a **section** argument (`string`) that **reuses the keyboard-focus section ids** already in `video-picker.slint`: `"hero"`, `"cw"`, `"grid"`, or a shelf's folder path. A folder path is stable while shelves stream in (`shelves_complete == false`); a shelf index isn't. `PickerUiController::focus_activate()` passes its focused section the same way.
- `PickerUiController` turns (section, current snapshot `nav_kind`, search query, path) into the `QueueRequest` (§3.1): `"grid"` in `Folder` → `direct_videos` in order; `"grid"` in `ContinueWatching` / `Recent`, `"cw"` and `"hero"` → provisional queue + sibling-folder resolution; a shelf path → provisional queue + shelf resolution; `"grid"` in `Playlist` → the playlist's available entries. A non-empty search query sets the source kind to `Search`.
- `on_next_clicked` / `on_prev_clicked` (which `Action::Next` / `Action::Previous` already invoke through `KeyController`) call `queue.advance()` / `queue.back()` then `start_playback`, instead of `player->playlist_next()` / `playlist_prev()`. When the current file is a URL that mpv expanded itself (`playlist-count > 1`), they keep calling mpv.
- After every queue change, `main.cpp` pushes `has-next`, `has-prev`, `next-title`, `prev-title` to the UI.
- `on_eof_reached` → `EndHudController::on_eof()` (new, `src/app/end_hud_controller.{hpp,cpp}`): decides between HUD, countdown and immediate advance (§3.4), and owns the countdown `slint::Timer`.
- The *Open file…* and Drive-link paths build their queues from `LocalSource` sibling listing / the Drive index (§3.1).

### 7.5 Slint UI

New files:
- `ui/components/end-hud.slint`: `EndOfVideoHud` (§4). `MainWindow.end-hud-visible` = `end-hud-active` (C++) and full player and not Settings, so the mini tile and the library never show it.
- `ui/components/playlist-popover.slint`: `AddToPlaylistPopover` (list + inline field + duplicate confirmation state).
- `ui/components/autoplay-switch.slint`: compact labelled switch for the controls bar (wraps the settings `ToggleSwitch`).

Changes:
- `ui/theme.slint`: `ActivePopover.AddToPlaylist`; `PlaylistRow { id, name, count, contains }`; the Slint mirror `PickerNavKind` gains `Playlist`; `VideoEntry` gains `entry-id` (§5.6).
- `ui/components/controls.slint`: `in property <bool> autoplay`, `in property <bool> has-next`, `in property <bool> has-prev`, `in property <string> next-title`, `in property <string> prev-title`; `callback autoplay-toggled(bool)`, `callback add-to-playlist-clicked()`. The Next button binds `enabled` to `has-next`; Previous stays enabled while a file is loaded (§3.2). The new switch and button join the `has-hover` expression, so hovering them keeps the HUD up. Row 1's right cluster grows by ~120 px (the controls bar has no narrow breakpoint; the 640 px window minimum fits it). `IconButton.tooltip` is only the accessible label (there is no visual tooltip), so `Next: <title>` / `Previous: <title>` / `Restart` are screen-reader and test labels.
- `ui/components/mini-overlay.slint`: `list-plus` button, `callback add-to-playlist-clicked()`, and the top-right chip widened to three buttons.
- `ui/components/picker/video-picker.slint` / `shelf-row.slint`: `video-clicked(path, resume, section)`; context menu item `Add to playlist…` and, in playlist views, the editing items (§5.6).
- `ui/components/picker/sidebar.slint`: Playlists section.
- `ui/app-window.slint`: `MainWindow` properties `end-hud-active`, `end-hud-visible` (out), `end-hud-has-next` (false: end-of-queue form), `end-hud-next-title`, `end-hud-counting`, `end-hud-countdown` (float 0–1), `end-hud-seconds-left`, `autoplay`, `has-next`, `has-prev`, `next-title`, `prev-title`, `playlist-rows: [PlaylistRow]`, `playlist-popover-path`, `playlist-popover-video-title`, `playlist-popover-anchor` (window-space point); callbacks `end-hud-library()`, `end-hud-play-next()`, `end-hud-replay()`, `autoplay-toggled(bool)`, `playlist-add(string id)`, `playlist-create-and-add(string name)`, `playlist-add-again(string id)`, `playlist-filter-changed(string)`.
- New icon assets (Lucide): `list-plus.svg`, `house.svg`. `skip-forward.svg` and `rotate-ccw.svg` already exist in `ui/assets/icons/`.

### 7.6 Library changes

- `LibraryNavKind::Playlist`: `navigate(Playlist, playlist_id)` builds a snapshot from `PlaylistStore::get()`; entries are resolved through the existing sources (`LocalSource` / `DriveSource`) for title, thumbnail and availability. Thumbnails reuse the normal scheduler.
- Rescan when `PlaylistStore::on_changed` fires and the current view is that playlist.
- `LibraryService::resolve_queue(QueueQuery, std::function<void(std::vector<QueueItem>)>)` runs on the library worker for §3.1.1. `QueueQuery` is either *siblings of a playback path* (`parent_folder` + non-recursive `list`, name sort) or *shelf folder* (the same `walk(folder, kShelfTraversalBudget)` + `sort_items` the shelf used, with the snapshot's search filter). Titles come from the same `make_video_item` path as cards, so queue titles match card titles. The callback is posted to the GUI thread.
- `LibraryService` depends only on a narrow read interface of `PlaylistStore` (`get`, `on_changed`), keeping the library testable without the store's writer thread.

### 7.7 Config

In `PlaybackConfig` ([include/mpvx/config.hpp](../include/mpvx/config.hpp)):

```cpp
[[=cfg::label("Autoplay"), =cfg::help("Play the next video in the queue when one ends.")]]
bool autoplay = false;

[[=cfg::label("Autoplay countdown"), =cfg::help("Seconds to show the next video before it starts. 0 starts it right away."),
  =cfg::range{0, 10, 1}, =cfg::unit("s")]]
int autoplay_delay = 0;
```

The switches in the player write `playback.autoplay` through the same field-write path the settings page uses (`find_config_field("playback", "autoplay")`).

---

## 8. Testing & Verification

**Unit (Catch2):**
- `PlaybackQueue`: build from a list with a middle start; Previous reaches earlier items; Next disabled at the end; wrap with loop queue; `back()` at 0.
- `serialize_playlist` / `parse_playlist`: round trip; escaping of tabs/newlines in titles and paths; unknown line types preserved; malformed input rejected without crashing.
- `PlaylistStore`: `list_by_changed` order (add/remove/move update it, rename doesn't); `containing` by media key; duplicate entries keep distinct entry IDs; Undo removes only the added entry; delete moves to `.trash/`.
- Queue building (§3.1) per section, using a library snapshot fixture: grid order follows the sort; Continue Watching gives the clicked video's folder; folder shelves use the full folder, not the preview cap.
- `Player`: `on_eof_reached` fires once per end with an `av://lavfi` source, re-arms after seeking back, never fires with loop mode File, **does fire with loop mode Playlist and a single file** (the §3.5 regression), and doesn't fire for a file superseded by a newer `load_file`.
- `PlaybackQueue::resolve`: applies for the current generation; ignored after `replace`; keeps the queue of one when the current path isn't in the list.

**Headless Slint UI tests** (existing `test_cloud_ui.cpp` style):
- End HUD: three controls present; switch bound to `autoplay`; end-of-queue form hides the switch; Esc dismisses.
- Add popover: preselects the most recent playlist; Enter adds; typing filters and selects the first match; the `Create "<text>"` row appears for a non-matching name and Enter on it creates + adds; Enter with an empty field adds to the preselected row; selecting a ✓ row shows the duplicate confirmation with Cancel focused.
- End HUD keys: Space activates *Play next* and doesn't toggle pause; Esc dismisses the HUD without leaving the player.

**Fuzz:** `mpvx_fuzz_playlist_parse` (built-in driver, like the existing config fuzzers).

**Manual** (no automated GUI launches): a script in `scripts/` that prepares a folder of short `lavfi`-generated clips, plus steps: play the third clip → Previous reaches clip 2; let a clip end with Autoplay off → HUD; turn the switch on → next clip starts; let it end → the following clip starts with no HUD; set a 3 s countdown in Settings → HUD with countdown; set loop mode to Loop queue on the last clip → it wraps to clip 1; repeat in the mini player and check the tile **stays a tile** when the next clip starts; click a card in a Home shelf with more than 20 videos → Next reaches video 21.

---

## 9. Phasing

| Phase | Scope |
| :--- | :--- |
| **1a** | `PlaybackQueue`, queue building (§3.1), Next/Previous rewiring, `on_eof_reached`, End-of-video HUD, Autoplay (config + switches + countdown). |
| **1b** | `PlaylistStore`, add popover with duplicate confirmation, all entry points (§5.5), Undo toast, sidebar section, playlist view and editing, Save queue as playlist. |
| **1c** | *Up Next* popover, queue editing, *Play next* / *Add to queue* (§3.9). |
| **1.1** | Drag-and-drop reordering; local re-matching (§5.7) if not done in 1b. |
| **2** | Google Drive storage (§10). |

---

## 10. v2: Playlists on Google Drive

### 10.1 Storage modes

Every playlist always keeps its **local file**. Drive storage is a per-playlist switch:

| Mode | Meaning |
| :--- | :--- |
| **Local** | Today's v1 behaviour. |
| **Drive + local backup** | The playlist lives in a Drive account; the local file is a full copy that is kept in sync and used offline. |
| **Drive only** | Same sync; the local copy is treated as a cache: it's removed when the playlist is removed from Drive or when the account is removed from mpvx. |

The switch is in the playlist's header menu: `Store in Google Drive ▸ <account>` and, once on, `Keep a local backup` (on by default).

### 10.2 Where on Drive

- `mpvx/Playlists/<name>.mpvx-playlist.tsv` inside the account's app-created `mpvx` folder (`ensure_mpvx_folder`, `src/cloud/service.cpp`). The existing `drive.file` scope can create and update it; no new consent.
- Tagged with `appProperties`: `mpvx_kind=playlist`, `mpvx_playlist_id=<id>`, `mpvx_ver=1`. The file ID is stored locally as the line `drive	<account>	<fileId>`.
- The same TSV bytes as the local file (§5.2), uploaded as `text/tab-separated-values`.
- **Discovery:** an explicit `files.list` query, `appProperties has { key='mpvx_kind' and value='playlist' } and trashed = false`, per account at startup and when the change feed reports a change under `mpvx/Playlists`. Don't rely on the library's Drive index for this: it indexes library roots and video files, and the user may have removed the `mpvx` folder from their roots. Files that have no local copy appear in the sidebar on other machines automatically (as *Drive only*). `drive.file` covers files the app created on any device with the same OAuth client.
- **Renames** rename the Drive file too; two playlists may share a name (Drive allows it), since identity is `mpvx_playlist_id`.

### 10.3 Sync

- **Upload:** after a local change, debounced 3 s; `files.update` with media. Failures retry with the transfer queue's back-off and show a sync badge on the sidebar row.
- **Download:** when the change feed reports the file changed (`modifiedTime` / `headRevisionId` differ from the last synced value), download and merge.
- **Offline:** edits apply locally and are uploaded on reconnect.

### 10.4 Merging

Two devices can edit the same playlist. Last-writer-wins would lose additions, so entries are merged by ID:

- Each removal leaves a tombstone line `removed	<entry-id>	<removed_at>`; tombstones older than 90 days are dropped. A device offline for longer than that can bring removed entries back; accepted.
- **Merge:** entries = (local ∪ remote) − (local tombstones ∪ remote tombstones), keyed by entry ID.
- **Order:** once a playlist is Drive-stored, **every** entry carries a fractional order key with its own timestamp (`order	<entry-id>	<key>	<set_at>`). New entries get a key after the current last one. For the same entry, the newer `set_at` wins, then the higher device-independent tiebreak (entry ID). Entries are sorted by key, then entry ID. (Per-playlist `changed_at` can't break per-entry conflicts: both devices bump it.) When a v1 file first moves to Drive, keys are assigned in its current order.
- Two devices appending at once give both new entries keys after the same last entry; the entry-ID tiebreak makes the order deterministic on both.
- **Name:** the newer rename wins (`renamed_at` line).
- `changed_at` after a merge is the max of both sides, so "last active" stays meaningful across devices.
- v1 files have none of these lines and merge as "everything added, nothing removed".

### 10.5 Mixed local and Drive entries

A Drive-stored playlist can contain local files. On another machine:
- Local entries are matched by file name + size within that machine's library roots (§5.7).
- Unmatched local entries show as *Unavailable — on another device*.
- The queue skips unavailable entries (§5.6).

### 10.6 Drive edge cases

| Situation | Behaviour |
| :--- | :--- |
| The account signs out / needs sign-in | Playlist stays readable from the local copy; edits queue up; badge `Not synced`. |
| The Drive file is deleted elsewhere | *Drive + local backup*: becomes Local, toast explains. *Drive only*: moved to local `.trash/` with a toast offering *Restore to Drive*. |
| The account is removed from mpvx | *Drive + local backup* playlists become Local; *Drive only* playlists are removed locally (still on Drive). |
| The user edits the TSV on Drive by hand | Parsed like any update; a parse failure leaves the local copy untouched and shows `Couldn't read the Drive copy`. |

---

## 11. Review Notes (2026-11-23)

Changes made after checking the spec against the code. None of them alters a resolved decision (§1.3).

| # | Problem found | Resolution |
| :--- | :--- | :--- |
| R1 | `set_loop_mode(Playlist)` sets mpv `loop-playlist=inf`. With mpv holding one file, mpv reloads that file at its end: no EOF, so *Loop queue* would act like *Loop file*. | `loop-playlist` only while `playlist-count > 1`; mpvx wraps its own queue (§3.5, §7.3). |
| R2 | `start_playback` calls `mini->leave_for_load()` and switches to the full player, so autoplay in the mini tile would expand the tile. | `StartOptions::keep_surface` for queue moves (§3.7, §7.4). |
| R3 | Shelves are capped at 20 inside `LibraryViewSnapshot`, so "the full folder list comes from the snapshot" was impossible. Shelves are also recursive walks, not one folder. | Asynchronous queue resolution with a provisional queue of one (§3.1.1, §7.6). |
| R4 | Search isn't a separate list; it filters the current view. A `"search"` section can't be emitted. | Search modifies the clicked section's queue and the source kind (§3.1, §7.4). |
| R5 | Proposed section ids (`"shelf:<index>"`, `"continue"`…) duplicated the keyboard-focus ids already in `video-picker.slint`, and shelf indexes shift while shelves stream in. | Reuse `"hero"`, `"cw"`, `"grid"`, shelf folder path (§7.4). |
| R6 | `PlayerCallbacks` run on the mpv event thread; `eof_reached_` is cleared in several places without an mpv event; a superseded file could report EOF. | Threading, edge and superseded-file rules (§3.3). |
| R7 | Previous was both "disabled via `has-prev`" and "at `pos == 0`, restarts". | Previous is always enabled while a file is loaded (§3.2, §7.5). |
| R8 | Every `Action` has exactly one `Ctx`; "Player, Mini" isn't expressible. | `Mini*` twins, as with `MiniPlayPause`; `ToggleAutoplay` is `Global` (§6). |
| R9 | End HUD keys collide with `Space` = `PlayPause` and the layered `Esc` = `Back`. | HUD `FocusScope` takes Enter/Space first; new Back layer (§4.3). |
| R10 | Add popover: "Enter in the empty field creates" contradicted "first row preselected, Enter adds". Typing and arrowing between field and rows was undefined. | Focus stays in the field; selection is a highlight; explicit `Create "<text>"` row (§5.3). |
| R11 | Duplicates in a playlist share `VideoEntry.id`, breaking keyboard focus and "Remove from playlist". | `entry-id` on cards in playlist views (§5.6). |
| R12 | `ToggleSwitch.label` is only an accessible label; the Slint nav mirror is `PickerNavKind`, not `LibraryNavKind`; the idleness rule is Mini Player Spec §8, not §3.7; the mini hover scrim is a gradient, not `#00000066`. | Corrected references (§3.3, §4.1, §7.5). |
| R13 | v2 order conflicts were broken by per-playlist `changed_at`, which both devices bump; entries without order keys had no defined position; discovery relied on the library index. | Per-entry order timestamps, keys for every entry, explicit `appProperties` query (§10.2, §10.4). |
| R14 | Pending playlist writes could be lost on quit. | Flush in `PlaylistStore`'s destructor (§5.2). |

### 11.1 Open questions

1. **`P` in the library with a focused card.** Today `P` from the mini context adds the *playing* video. Should `P` add the *focused card* when the picker has keyboard focus on one? That would need `Ctx::Picker` and can't share `P` with `Ctx::Mini` (they overlap). Recommendation: leave it to the card context menu in v1.
2. **Autoplay and watched videos.** §3.2 doesn't skip watched videos for manual Next. Should *autoplay* skip them (e.g. rewatching a season where later episodes are watched)? Recommendation: no, consistent with manual Next; revisit if users ask.
3. **Queue of one + Loop queue + Autoplay** replays the file forever, which is *Loop file* by another route. Acceptable, or should Loop queue with one item show the end-of-queue HUD? Recommendation: accept.
