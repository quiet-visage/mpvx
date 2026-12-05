# Watch History, Continue Watching & Playback Resume — Hardened Architecture & Technical Specification

> **Document Status:** `PROPOSED (Hardened)` (authored 2026-11-29 after full codebase audit)  
> **Related Specs:** [Video Picker UI Spec](video-picker-ui-spec.md) · [Glass Visual Language UI Spec](glass-visual-language-ui-spec.md) · [Mini Player UI Spec](mini-player-ui-spec.md) · [Playlists & Watch Queue Spec](playlists-queue-spec.md) · [Google Drive Spec](google-drive-spec.md) · [Configuration UI Spec](configuration-ui-spec.md)  
> **Target Toolchain & Dependencies:** C++26, Slint `1.19.0`, `libmpv` 2.5. No new dependencies; must build with `MPVX_ENABLE_CLOUD=OFF` and `ON`.

This specification addresses all correctness bugs, concurrency races, persistence hazards, performance bottlenecks, configurability gaps, and UX deficiencies discovered in **mpvx**'s watch history, "last watched" surfaces (Hero, Continue Watching, History, Recently Added), and continue-watching resume pipeline.

---

## 1. Goals, Non-Goals & Design Decisions

### 1.1 Goals
1. **Never lose or corrupt a resume position.** Cross-file races, early `0:00` ticks, brief `< start` opens, concurrent multi-instance flushes, or 1 MiB file-size cliffs must never clobber or wipe watch history.
2. **One canonical definition of in-progress and completed.** A single `double`-precision `WatchThresholdPolicy` in C++ drives resume eligibility, Continue Watching membership, Hero/Card UI state, and live frame capture—no duplicated `0.05` / `0.95` float literals across Slint and C++.
3. **Works for every video length—and adapts to user preference.** Default hybrid capped thresholds handle 10-second clips through 10-hour VODs out of the box, while exposing clean, reflection-driven `config.toml` tuning for thresholds, rewind back-step, retention cap, flush cadence, live frame capture, and privacy/pause-tracking.
4. **Authoritative EOF completion.** Reaching the end of a file always marks it watched, regardless of container duration drift or sparse `time-pos` ticks.
5. **Zero-stall, low-allocation hot path.** Playback progress updates perform zero syscalls, zero heap allocations, and zero `fsync()` stalls on the playback/UI hot paths; library scans acquire watch-history state in O(1) via copy-on-write immutable snapshots.
6. **Clean, testable domain architecture.** Watch-history policy, parsing, eviction, and transactional multi-instance merge live in a dedicated `WatchHistoryStore` module rather than bloating `LibraryService`.
7. **Real "Last Watched" visibility & live consistency.** Users can inspect watch history (including finished videos and external/URL plays), remove individual items, reset in-progress videos in one click, and prune missing local files, while Hero/cards/badges stay live during Mini Player playback.

### 1.2 Non-Goals
- Cloud sync of `watch-history.tsv` across devices (deferred to a future Drive sync spec).
- Per-profile or multi-user watch history.
- Scrobbling integrations (Trakt, Simkl, Anilist).

### 1.3 Design Decisions

| # | Question | Decision | Where specified |
| :--- | :--- | :--- | :--- |
| 1 | What thresholds define "in progress" vs "completed"? | **Configurable hybrid capped thresholds** (defaults: past start at `min(dur * 5%, 60s)`; completed at `dur - pos <= min(dur * 5%, 120s)` or authoritative EOF). | §3.1, §3.3, §3.4 |
| 2 | Should opening a partly-watched video and closing before the start threshold erase its old resume position? | **No.** Prior in-progress/watched state is preserved until the new session crosses the start threshold. Explicit reset uses *Reset watch progress*. | §3.2 |
| 3 | How should `start=<sec>` interact with `loop-file=inf`? | Keep `start=<sec>` on `loadfile` for zero-waste open/seek (critical for Drive), then clear `start=none` on `MPV_EVENT_PLAYBACK_RESTART` (and after fallback seeks) so looping returns to `0:00`. | §4.3 |
| 4 | Should **Recent** be replaced or kept alongside **History**? | Keep **Recent** renamed to **Recently Added** (file `mtime_ns`), and add a dedicated **History** (*Last Watched*, sorted by `last_watched_at` desc) sidebar view. | §6.1 |
| 5 | Should external local files and URLs appear in Continue Watching and History? | **Yes.** External local files (still on disk) and URLs appear in Continue Watching and History. Missing local files are hidden from Continue Watching and shown as unavailable (removable) in History. | §6.2 |
| 6 | Should live playback frame capture overwrite embedded cover art or poster sidecars? | **No.** Cover/sidecar art is preserved; playback frames are captured only when `library.capture_playback_frames` is enabled and the video is in-progress without artwork, and are invalidated on watched/reset. | §6.4 |
| 7 | What happens when clicking the video already playing in the Mini Player? | If `resume == true`, **expand the Mini Player** (and unpause if paused) without reloading/re-buffering. If `resume == false` (*Play from beginning*), seek to `0:00`, unpause, and expand. | §4.5 |
| 8 | Should the top-bar Sort pill show on chronological views? | **No.** Hide it (`sort-hidden`) on `ContinueWatching`, `History`, and `Recent` (same rule as `Playlist`), since their chronological ordering is the view's identity. | §6.6 |
| 9 | Should `parse_watch_history()` eagerly promote `w_flag == 0` entries to `watched = true`? | **No.** `w_flag` on disk is authoritative for explicit completion; `is_in_progress(policy)` evaluates active thresholds dynamically so loosening thresholds in Settings never loses recoverable progress. | §3.1, §5.3 |
| 10 | How do concurrent `mpvx` instances avoid lost updates and `.tmp` collisions? | PID-unique temp files in `write_file_atomic()` + advisory `flock(2)` on `watch-history.tsv.lock` around T3's `stat → read → merge → rename` critical section. | §5.4 |
| 11 | How should periodic saves balance crash safety vs I/O stalls? | **Tiered durability:** periodic in-playback flushes use atomic rename without `fsync` (`durable = false`, survives process crashes with zero T3 stall); lifecycle transitions (pause, stop, EOF, clear/reset/prune, shutdown) use `durable = true`. | §5.7 |
| 12 | How should users tune resume behavior without editing code? | First-class reflection-driven settings in `[playback]` and `[library]` (`config.toml` + Settings UI) with live hot-reload via `ConfigStore::on_changed`. | §3.4, §7.2 |

---

## 2. Audit Defect, Gap & Hardening Traceability Matrix

Every audit finding and architectural hardening requirement maps directly to a section in this specification:

| ID | Category | Finding / Hardening Requirement | Current Location | Fixed In |
| :--- | :--- | :--- | :--- | :--- |
| **B1** | High (Bug) | TOCTOU race in `on_time_pos` / `flush_progress_and_frame` writes file A's `pos`/`dur` under file B's `current_path_` | `src/main.cpp:1543-1554, 1590-1596` | §4.1 |
| **B2** | High (Bug) | `MPV_EVENT_PLAYBACK_RESTART` / `FILE_LOADED` missing superseded-load guard clears `opening_` / `resume_in_flight_` for the new file | `src/player.cpp:1244-1305` | §4.2 |
| **B3** | High (Bug) | Playing `< 5%` unconditionally overwrites prior `position_sec`, destroying resume position (and corrupting `watched` entry's `position_sec`) | `src/library.cpp:2843-2857` | §3.2 |
| **B4** | High (Bug) | `on_eof_reached` never marks the video watched; short/VBR clips ending with last `time-pos < 95%` stay stuck in Continue Watching | `src/main.cpp:1775-1780` | §3.3 |
| **B5** | High (Bug) | `read_small_file()` drops `watch-history.tsv` once `>= 1 MiB`; next flush wipes the file on disk | `src/library.cpp:171-183` | §5.3 |
| **B6** | High (Bug) | `HeroStage` renders duplicate `"Play"` + `"Play from start"` buttons when `0 < progress < 0.05` or `watched == true`, and shows bar for `< 5%` | `ui/components/picker/hero-stage.slint:158-185` | §6.3 |
| **B7** | High (Bug) | `save_playback_frame()` captures at `pos > 0` (e.g. `0:01` black frame), permanently overwriting cover art / sidecars and never reverting on watched/reset | `src/main.cpp:975, 1549`; `src/library.cpp:3865-3947` | §6.4 |
| **B8** | Medium (Bug) | `loadfile ... start=<sec>` causes `loop-file=inf` to loop back to `start=` instead of `0:00` | `src/player.cpp:336-341` | §4.3 |
| **B9** | Medium (Bug) | `float` vs `double` `0.95` rounding drift causes watched checkmark with `watched == false` | `include/mpvx/library.hpp:89-99`; `src/library.cpp:1798, 2851` | §3.1 |
| **B10** | Medium (Bug) | yt-dlp multi-item playlists (`playlist_count > 1`) save item 2+ progress under the playlist URL | `src/player.cpp:442-455` | §4.4 |
| **B11** | Medium (Bug) | Stale library progress, badges, and pinned Hero during Mini Player minimize, stop, EOF, queue advance, and `clear_watch_history` | `src/main.cpp:558-583, 897-906, 1354, 1810-1826` | §6.3, §6.5 |
| **B12** | Medium (Bug) | Sort pill visible in `ContinueWatching` and `Recent` views despite `run_scan()` ignoring `sort_mode` | `ui/app-window.slint:1043`; `src/library.cpp:3538-3562` | §6.6 |
| **B13** | Medium (Bug) | Symlinked paths (`/home` vs `/var/home`) create duplicate history keys and fail `LocalSource::contains()` / `visit_history_key()` | `src/main.cpp:2325`; `src/local_source.cpp:49-76, 133-138` | §5.2 |
| **B14** | Medium (Bug) | `clear_watch_history()` while a video is paused in Mini Player re-inserts it on shutdown flush | `src/library.cpp:2614-2627`; `src/main.cpp:2381` | §5.6 |
| **B15** | Medium (Bug) | `mark_watched(path, false)` leaves a ghost `0.0` entry with `last_watched_at = now` instead of erasing | `src/library.cpp:2894-2904` | §5.5 |
| **B16** | Medium (Bug) | `parse_watch_history()` accepts `nan`/`inf`/negatives, ignores trailing garbage, and keeps first duplicate instead of latest | `src/library.cpp:1788-1802` | §5.3 |
| **B17** | Low (Bug) | Multi-instance full-file overwrite; 60 Hz `cmd_cv_` wakeups when scanner busy; `flush_progress_and_frame` writes `dur <= 0` live streams | `src/library.cpp:2859-2870`; `src/main.cpp:1548` | §5.4, §5.7 |
| **G1** | Gap | No "Last Watched" / Watch History view (`Recent` sorts by file `mtime_ns`) | `src/library.cpp:3542-3562`; `ui/components/picker/sidebar.slint` | §6.1 |
| **G2** | Gap | Fixed `5%..95%` window breaks long movies/VODs (6–30 min dead zones at start and end) | `include/mpvx/library.hpp:96-99` | §3.1 |
| **G3** | Gap | Cannot reset watch progress on an in-progress video from the card context menu | `ui/components/picker/video-picker.slint:694-700` | §7.1 |
| **G4** | Gap | External local files and URLs are invisible in Continue Watching / History | `src/local_source.cpp:133-138`; `src/library.cpp:3280-3307` | §6.2 |
| **G5** | Gap | No single-entry history removal or stale-entry pruning | `src/app/settings_controller.cpp:826` | §7.2 |
| **G6** | Gap | Clicking the currently playing video reloads/re-buffers it instead of expanding the Mini Player | `src/main.cpp:1940-2001, 2199-2208` | §4.5 |
| **H1** | Hardening | `write_file_atomic()` uses fixed `<target>.tmp` without `O_EXCL` or `flock(2)`, allowing concurrent writers to truncate each other's temp file or lose updates | `src/fs_util.cpp:56-67` | §5.4 |
| **H2** | Hardening | `run_scan()` deep-copies the entire `watch_history_` map under `state_mutex_` on every scan; `history_key_for()` allocates `std::string` and would run `weakly_canonical()` at 60 Hz | `src/library.cpp:2843, 3262` | §5.1, §5.2 |
| **H3** | Hardening | Watch-history domain logic is embedded inside the 4,300-line `src/library.cpp` monolith, hindering isolated testing and fuzzing | `src/library.cpp` | §5.1, §9.2 |
| **H4** | Hardening | Periodic 10 s flushes call `fsync(fd)` + `fsync(dir)` on T3, stalling scans/queue resolutions on slow storage; 60 Hz `time-pos` ticks lock `state_mutex_` unnecessarily | `src/library.cpp:2842, 3093` | §5.7 |
| **H5** | Hardening | No user configurability for resume thresholds, context rewind, retention cap, flush cadence, playback frame capture, or pause-tracking privacy mode | `include/mpvx/config.hpp` | §3.4, §7.2 |

---

## 3. Watch Progress Model, Threshold Policy & User Configurability

### 3.1 `WatchThresholdPolicy` & Hybrid Capped Thresholds (Fixes B9, G2)

All threshold calculations live in a new header `include/mpvx/watch_history.hpp` (included by `include/mpvx/library.hpp`) in `double` precision—never re-derived from `float progress` in Slint or UI controllers:

```cpp
struct WatchThresholdPolicy {
    double start_ratio{0.05};     // [0.0, 0.25] — default 5%
    double start_max_sec{60.0};   // [0.0, 300.0] — default 60 s; 0.0 disables cap
    double end_ratio{0.05};       // [0.01, 0.25] — default 5%
    double end_max_sec{120.0};    // [0.0, 600.0] — default 120 s; 0.0 disables cap

    friend constexpr bool operator==(const WatchThresholdPolicy&, const WatchThresholdPolicy&) = default;
};

inline constexpr WatchThresholdPolicy kDefaultWatchThresholdPolicy{};

[[nodiscard]] constexpr double watch_start_threshold_sec(
    double duration_sec,
    const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy) noexcept
{
    if (duration_sec <= 0.0) return 0.0;
    const double pct = duration_sec * policy.start_ratio;
    return policy.start_max_sec > 0.0 ? std::min(pct, policy.start_max_sec) : pct;
}

[[nodiscard]] constexpr double watch_end_remaining_sec(
    double duration_sec,
    const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy) noexcept
{
    if (duration_sec <= 0.0) return 0.0;
    const double pct = duration_sec * policy.end_ratio;
    return policy.end_max_sec > 0.0 ? std::min(pct, policy.end_max_sec) : pct;
}

[[nodiscard]] constexpr bool is_watch_position_completed(
    double position_sec,
    double duration_sec,
    const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy) noexcept
{
    if (duration_sec <= 0.0) return false;
    return (duration_sec - position_sec) <= watch_end_remaining_sec(duration_sec, policy);
}

[[nodiscard]] constexpr bool is_watch_position_past_start(
    double position_sec,
    double duration_sec,
    const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy) noexcept
{
    if (duration_sec <= 0.0) return false;
    return position_sec >= watch_start_threshold_sec(duration_sec, policy);
}
```

**Mathematical invariant:** Because config validation bounds `start_ratio <= 0.25` and `end_ratio <= 0.25`, `watch_start_threshold_sec(d, p) < d - watch_end_remaining_sec(d, p)` holds strictly for every `d > 0.0` (the in-progress window is always at least 50% of `d`, never collapsing or inverting).

Examples with `kDefaultWatchThresholdPolicy`:

| Video Duration | Start Threshold (`in_progress` begins) | Completion Threshold (`watched` begins) |
| :--- | :--- | :--- |
| 10 s clip | `0.5 s` (5%) | `9.5 s` (`0.5 s` left) |
| 20 min episode (`1200 s`) | `60 s` (5%) | `19:00` (`60 s` left) |
| 40 min episode (`2400 s`) | `60 s` (2.5%) | `38:00` (`120 s` left) |
| 2 hour movie (`7200 s`) | `60 s` (0.83%) | `1:58:00` (`120 s` left) |
| 10 hour VOD (`36000 s`) | `60 s` (0.17%) | `9:58:00` (`120 s` left) |

`WatchHistoryEntry` methods:
- `progress()`: returns `1.0f` if `watched`, `0.0f` if `duration_sec <= 0.0 || position_sec <= 0.0`, else `static_cast<float>(std::clamp(position_sec / duration_sec, 0.0, 1.0))`.
- `is_in_progress(const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy)`: returns `!watched && is_watch_position_past_start(position_sec, duration_sec, policy) && !is_watch_position_completed(position_sec, duration_sec, policy)`.
- `effective_resume_position(double rewind_sec = 0.0, const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy)`: returns `0.0` if `!is_in_progress(policy)`, else `std::max(0.0, position_sec - std::max(0.0, rewind_sec))`.

`ScannedVideoItem` and Slint `VideoEntry` gain a precomputed `bool resumable` field set directly from `resume_enabled && watch.is_in_progress(policy)`. `HeroStage`, `VideoCard`, and `PickerUiController::focus_activate()` read `entry.resumable` and `entry.watched` exclusively—eliminating all `float` threshold comparisons in UI code.

### 3.2 Protecting Prior Progress Before the Start Threshold (Fixes B3)

In `WatchHistoryStore::record_progress(canonical_key, position_sec, duration_sec, now_sec, policy)`:
1. Reject if `!config.record_watch_history`, `canonical_key.empty()`, non-finite `position_sec` / `duration_sec`, or `duration_sec <= 0.0` (live streams / unknown duration).
2. Clamp `pos = std::clamp(position_sec, 0.0, duration_sec)`.
3. Look up existing entry using heterogeneous `std::string_view` lookup (zero allocation on hit):
   - **If `is_watch_position_completed(pos, duration_sec, policy)`:**
     - Set `entry.position_sec = duration_sec`, `entry.duration_sec = duration_sec`, `entry.watched = true`, `entry.last_watched_at = now_sec`.
     - Return `RecordOutcome::Completed` (triggers lifecycle durable flush + playback-frame invalidation).
   - **Else if `is_watch_position_past_start(pos, duration_sec, policy)`:**
     - Set `entry.position_sec = pos`, `entry.duration_sec = duration_sec`, `entry.watched = false` (rewatching a finished video re-enters Continue Watching), `entry.last_watched_at = now_sec`.
     - Return `RecordOutcome::Updated`.
   - **Else (`pos < watch_start_threshold_sec(duration_sec, policy)`):**
     - **If an existing entry is already present** (either `entry.is_in_progress(policy)` or `entry.watched`): **do not modify `entry.position_sec`, `entry.watched`, or `entry.last_watched_at`**, and do not mark dirty. (Update `entry.duration_sec` only if it was `<= 0.0`.)
     - **If no entry exists yet:** do not create an entry yet (avoids polluting `watch-history.tsv` with accidental 2-second opens).
     - Return `RecordOutcome::Ignored`.

### 3.3 Authoritative EOF Completion & Resume Rewind (Fixes B4)

- Add `LibraryService::record_playback_completed(std::string_view key_or_path, double duration_sec)`:
  - Respects `config.record_watch_history` (no-op if disabled).
  - Sets `entry.watched = true`, `entry.duration_sec = (duration_sec > 0.0 ? duration_sec : entry.duration_sec)`, `entry.position_sec = entry.duration_sec`, `entry.last_watched_at = now_sec`, marks dirty, and schedules an immediate **durable** flush (`FlushMode::Durable`).
  - Invoked from `PlayerCallbacks::on_eof_reached` (using the atomic snapshot's `canonical_key` and `duration_sec`, §4.1) **before** `EndHudController::on_eof()` runs, so even if Autoplay has `delay == 0` and immediately loads the next item (including a duplicate playlist entry), the finished item is already marked `watched = true`.
  - On EOF, `capture_frame` is **not** called (end credits/black frames must not overwrite thumbnails).
- **Resume rewind (`playback.resume_rewind_s`):**
  - When computing the resume target in `start_playback()`, use `entry.effective_resume_position(cfg.playback.resume_rewind_s, policy)`.
  - Default is `0 s` (exact position). Users who prefer a brief recap when resuming can set `1–15 s`.

### 3.4 User Configuration & Tuning (`config.toml` Reflection Schema, H5)

All tunable parameters are declared in `include/mpvx/config.hpp` using mpvx's existing C++26 reflection annotations (`[[=cfg::...]]`), so TOML parsing/serialization, validation, Settings UI rows, reset-to-default, and fuzz dictionary generation stay automatically synchronized.

#### `[playback]` (`PlaybackConfig` — Settings → Playback, group `"Resume"`)

| Field (`config.toml` key) | Type | Default | Range / Step / Unit | Behavior |
| :--- | :--- | :--- | :--- | :--- |
| `resume` *(existing)* | `bool` | `true` | — | Auto-resume in-progress videos on open. When `false`, opening a video starts at `0:00` and Hero/Card show `"Play"` instead of `"Resume"` (history is still recorded unless `library.record_watch_history = false`). |
| `resume_rewind_s` | `int` | `0` | `0..15`, step `1`, `"s"` | Seconds subtracted from saved position when resuming (clamped at `0.0`). |
| `resume_start_pct` | `int` | `5` | `0..25`, step `1`, `"%"` | Percentage watched before progress is saved (`start_ratio = pct / 100.0`). |
| `resume_start_cap_s` | `int` | `60` | `0..300`, step `5`, `"s"` | Maximum start threshold in seconds (`0` disables the cap). |
| `watched_end_pct` | `int` | `5` | `1..25`, step `1`, `"%"` | Remaining percentage at which a video auto-completes (`end_ratio = pct / 100.0`). |
| `watched_end_cap_s` | `int` | `120` | `0..600`, step `10`, `"s"` | Maximum remaining seconds at which a video auto-completes (`0` disables the cap). |

#### `[library]` (`LibraryConfig` — Settings → Library, group `"Watch history"`)

| Field (`config.toml` key) | Type | Default | Range / Step / Unit | Behavior |
| :--- | :--- | :--- | :--- | :--- |
| `record_watch_history` | `bool` | `true` | — | Master tracking toggle (privacy/incognito mode). Turning `false` pauses all new progress writes and EOF marks without deleting existing history. |
| `capture_playback_frames` | `bool` | `true` | — | Enables live playback frame capture for in-progress videos that lack cover/sidecar artwork (§6.4). |
| `max_history_entries` | `int` | `10000` | `100..50000`, step `100` | Soft retention cap for `watch-history.tsv`. Oldest non-in-progress entries are evicted first (§5.3). |
| `history_flush_interval_s` | `int` | `10` | `5..60`, step `5`, `"s"` | Periodic non-durable flush cadence during active playback (§5.7). |
| `prune_missing_watch_history` | `cfg::action` | — | Button | Removes entries whose local file path no longer exists on disk (§7.2). |
| `clear_watch_history` *(existing)* | `cfg::action` | — | Danger Button | Clears all entries from `watch-history.tsv` (§5.6). |

#### Live Config Reactivity
- Add `WatchHistoryConfig` (combining `WatchThresholdPolicy`, `resume_enabled`, `record_watch_history`, `capture_playback_frames`, `max_history_entries`, `history_flush_interval_ms`) and `LibraryService::set_watch_history_config(WatchHistoryConfig)`.
- Wired in `src/app/config_bridge.cpp` and `SettingsController` (`ConfigStore::on_changed` / `on_replaced`):
  - Updates `WatchHistoryStore` atomically under `state_mutex_`.
  - If `policy` or `resume_enabled` changed, bumps `nav_epoch_` and triggers `pending_rescan_ = true` so Continue Watching, Hero, and `resumable` flags update immediately without restart.
  - If `max_history_entries` shrank below current entry count, schedules a background flush to apply eviction cleanly.

---

## 4. Playback & Resume Lifecycle

### 4.1 Atomic `PlaybackProgressSnapshot` & Pre-Canonicalized Keys in `Player` (Fixes B1, H2)

Eliminate both the TOCTOU race and 60 Hz canonicalization syscalls by introducing an atomic snapshot struct in `include/mpvx/player.hpp`:

```cpp
struct PlaybackProgressSnapshot {
    std::string path;           // raw playback path / URI (for UI & display)
    std::string canonical_key;  // pre-computed history key (0 syscalls on time-pos hot path)
    double position_sec{0.0};
    double duration_sec{0.0};
    uint64_t load_gen{0};
    bool can_record{false};
};
```

- `Player::load_file(std::string_view path)` computes `canonical_key = LibraryService::history_key_for(path)` **once** outside `mutex_` (before `mpv_command_async`), then under `mutex_` atomically sets:
  - `file_loaded_ = false`, `opening_ = true`, `resume_in_flight_ = (resume_sec > 0.0)`, `time_pos_ = 0.0`, `duration_ = 0.0`, `current_path_ = path`, `current_history_key_ = std::move(canonical_key)`, `effective_path_.clear()`, `effective_history_key_.clear()`, and increments `load_gen_` (`load_requests_`).
- `Player::progress_snapshot() const` acquires `mutex_` once and returns `{active_path, active_key, time_pos_, duration_, load_gen_, can_record}` where:
  - `active_path` / `active_key` use `effective_path_` / `effective_history_key_` when `playlist_count_ > 1 && !effective_path_.empty()`, otherwise `current_path_` / `current_history_key_`.
  - `can_record = file_loaded_ && !opening_ && !resume_in_flight_ && !active_key.empty() && (started_request_ == load_gen_)`.
- `Player::stop()` and non-superseded `MPV_EVENT_END_FILE` clear `file_loaded_`, `current_path_`, `current_history_key_`, `effective_path_`, and `effective_history_key_` under `mutex_`.
- `callbacks.on_time_pos` and `flush_progress_and_frame` consume `player->progress_snapshot()` exclusively. It is structurally impossible for file A's `pos`/`dur` to be attributed to file B.
- Remove the duplicated `MiniPlayerController::flush_progress()` method in `src/main.cpp` and share the single `flush_progress_and_frame` helper.

### 4.2 Superseded-Load State Machine & Guards (Fixes B2)

`Player` enforces a strict generation-guarded load lifecycle on the mpv event thread:

```
Idle ──load_file(gen=N)──▶ Opening(N) ──START_FILE(started=N)──▶ Loading(N)
                                                                     │
                             ┌───────FILE_LOADED (started==N)────────┘
                             ▼
                     Loaded / Resuming(N) ──PLAYBACK_RESTART (started==N)──▶ Playing(N)
                                                                                │
                                                       END_FILE (started==N) ───┘──▶ Idle
```

Any event arriving while `load_requests_.load(std::memory_order_acquire) != started_request_` belongs to a superseded load and **must not** clear `opening_`, `resume_in_flight_`, or `current_path_` for the newer load:

```cpp
case MPV_EVENT_FILE_LOADED: {
    if (load_requests_.load(std::memory_order_acquire) != started_request_) {
        break;  // superseded by a newer load_file()
    }
    // ... fallback resume seek if pending_resume_sec_ > 0, set file_loaded_ = true ...
    break;
}

case MPV_EVENT_PLAYBACK_RESTART: {
    if (load_requests_.load(std::memory_order_acquire) != started_request_) {
        break;  // belongs to a superseded file; preserve new file's opening/resume flags
    }
    opening_.store(false, std::memory_order_release);
    seeking_.store(false, std::memory_order_release);
    if (!resume_fallback_seek_) {
        if (resume_in_flight_.exchange(false, std::memory_order_acq_rel)) {
            clear_start_option_after_resume();  // §4.3
        }
    }
    recompute_buffering_state();
    break;
}
```

### 4.3 Clearing `start=` After Resume & Fallback Seek Edge Cases (Fixes B8)

When `load_file()` passes `start={:.2f}` as a per-file option, mpv retains `start` for that playlist entry, causing `loop-file=inf` to loop back to `start=` instead of `0:00`:
- Right after `resume_in_flight_` transitions `true → false` on `MPV_EVENT_PLAYBACK_RESTART` (both for direct `start=` resumes and after a `resume_fallback_seek_` completes), `Player` calls:
  ```cpp
  const char* none = "none";
  mpv_set_property_async(mpv_, 0, "start", MPV_FORMAT_STRING, &none);
  ```
- Result: initial open still seeks directly to `resume_sec` (preserving Drive bandwidth savings), and subsequent `loop-file=inf` wraps cleanly to `0:00`.
- **Short/re-encoded file guard:** If a file was re-encoded shorter than its saved `resume_sec` and mpv hits EOF immediately while `resume_in_flight_ == true`, do not call `record_playback_completed()` until `resume_in_flight_` has cleared (or `time_pos` has advanced), preventing a stale resume target from silently marking a replaced file watched.

### 4.4 yt-dlp Multi-Item Playlists (Fixes B10)

Observe mpv's `path` property (in addition to `playlist-pos` / `playlist-count`):
- When `playlist_count_ > 1`, `Player` updates `effective_path_` and `effective_history_key_` from mpv's observed `path` property on `MPV_EVENT_FILE_LOADED` (while keeping `current_path_` / `current_history_key_` as the loaded URI for single-file local/Drive playback so `gdrive://` URIs are never rewritten).
- Progress recording and EOF completion use `effective_history_key_` when `playlist_count_ > 1`, so item 2+ of a YouTube playlist never overwrites the playlist URL's watch history.

### 4.5 Clicking the Currently Playing Video (Fixes G6)

In `start_playback(target, opts)` (`src/main.cpp`):
- Compare `LibraryService::history_key_for(target)` against `player->progress_snapshot().canonical_key` while `player->is_file_loaded() || player->is_opening()`.
- If they match and `!opts.keep_surface`:
  - If `opts.resume`: call `mini->expand()` and `player->play()` (unpauses if paused in the pill). Do **not** call `player->load_file(target)`.
  - If `!opts.resume` (*Play from beginning* / *Play from start*): call `mini->expand()`, `end_hud->reset()`, `player->seek(0.0, true)`, and `player->play()`.

---

## 5. Watch History Architecture, Persistence & Multi-Instance Safety

### 5.1 Cohesive `WatchHistoryStore` Module & Copy-on-Write Snapshots (H2, H3)

Extract all watch-history domain logic out of `src/library.cpp` into `include/mpvx/watch_history.hpp` and `src/watch_history.cpp`:

- **Heterogeneous zero-allocation map:**
  ```cpp
  struct TransparentStringHash {
      using is_transparent = void;
      [[nodiscard]] size_t operator()(std::string_view sv) const noexcept;
      [[nodiscard]] size_t operator()(const std::string& s) const noexcept { return (*this)(std::string_view{s}); }
      [[nodiscard]] size_t operator()(const char* s) const noexcept { return (*this)(std::string_view{s}); }
  };

  using WatchHistoryMap = std::unordered_map<
      std::string, WatchHistoryEntry, TransparentStringHash, std::equal_to<>>;
  ```
  All lookups (`find`, `contains`) accept `std::string_view` with **zero heap allocations**.

- **Copy-on-Write Immutable Snapshot for Scans:**
  - `WatchHistoryStore` maintains `std::shared_ptr<const WatchHistoryMap> cached_snapshot_` and `uint64_t mutation_gen_`.
  - `WatchHistoryStore::snapshot()` (called by `run_scan()` and `run_queue_job()` on T3):
    - If `cached_snapshot_` matches `mutation_gen_`, returns `cached_snapshot_` in **O(1) (< 100 ns)**—no full-map copy!
    - Only rebuilds `cached_snapshot_` when a mutation actually occurred since the last snapshot.
  - `ScanInputs` holds `std::shared_ptr<const WatchHistoryMap>` instead of copying `std::unordered_map<std::string, WatchHistoryEntry>` per scan.

- **`WatchHistoryStore` public surface:**
  - `load_from_disk(const std::filesystem::path& file)` (strict parse + canonical migration + circuit breaker)
  - `record_progress(std::string_view canonical_key, double pos, double dur, int64_t now_sec)`
  - `record_completed(std::string_view canonical_key, double dur, int64_t now_sec)`
  - `mark_watched(std::string_view canonical_key, bool watched, int64_t now_sec)`
  - `remove_entry(std::string_view canonical_key)`
  - `clear_all(int64_t now_sec)` (increments `clear_epoch_`)
  - `prune_missing_local(std::function_ref<bool(std::string_view)> exists_fn)` (injectable predicate for fast deterministic unit tests!)
  - `flush_to_disk(const std::filesystem::path& file, FlushMode mode)` (runs on T3 with `flock(2)` merge)
  - `get(std::string_view canonical_key) const`
  - `snapshot() const`
  - `set_config(WatchHistoryConfig)` / `config() const`
  - `stats() const` (diagnostic counters, §8.4)

### 5.2 Canonical Local Path Keys Without Hot-Path Syscalls (Fixes B13, H2)

- Add `canonicalize_local_path(std::string_view path)` in `src/fs_util.hpp/.cpp`:
  - For local paths (starting with `/` or relative paths without `://`): resolve with `std::filesystem::weakly_canonical(p, ec)`. On error, fall back to `std::filesystem::absolute(p, ec).lexically_normal()`.
  - Never throws; rejects embedded NUL bytes cleanly.
- `LibraryService::history_key_for(std::string_view path)`:
  - `gdrive://...` file URI → `gdrive:<fileId>` (unchanged, 0 syscalls).
  - Other URIs (`http://`, `https://`, etc.) → unchanged (0 syscalls).
  - Local path → `canonicalize_local_path(path)`.
- **Zero-syscall fast paths:**
  1. **Playback hot path:** `Player::load_file()` pre-computes `canonical_key` once on open (§4.1); `on_time_pos` and `flush_progress_and_frame` pass `snap.canonical_key` directly, performing **0 `weakly_canonical` syscalls** during playback.
  2. **Library scanning:** `LocalSource::LocalSource(fs::path root)` stores `canonical_root_ = canonicalize_local_path(root.string())` once at construction. Because `LocalSource::list()` and `walk()` do not descend into symlinked directories, `LocalSource::history_key(const SourceEntry& e)` derives non-symlinked child keys via pure string prefix replacement (`root_str_` → `canonical_root_`) with **0 syscalls per file**. Only symlinked files or external paths invoke `canonicalize_local_path()`.
  3. **Bounded lookup cache:** `LibraryService` keeps a small 256-entry LRU/ring cache for ad-hoc `canonicalize_local_path()` calls (`get_watch_entry`, `mark_watched`, `resolve_cache_key_for`), cleared on `set_roots()` or `clear_watch_history()`.
- CLI startup in `src/main.cpp` uses `canonicalize_local_path(arg)`.
- **One-time migration on load:** When `WatchHistoryStore::load_from_disk()` loads `watch-history.tsv`, any local key that canonicalizes to a different string is merged into the canonical key (keeping the entry with the higher `last_watched_at`, or the watched/higher-progress entry on tie) and marks the store dirty.

### 5.3 Unbounded Reader, Strict Parser, Circuit Breaker & Soft Cap (Fixes B5, B16)

1. **Dedicated bounded reader (`read_watch_history_file`):**
   - Replace `read_small_file(history_file_)` (1 MiB cliff) with a reader allowing up to **16 MiB** (`kMaxWatchHistoryFileBytes = 16 * 1024 * 1024`).
   - **Circuit breaker (`load_failed_`):** If the file exists on disk but fails to open due to I/O error or exceeds 16 MiB, log a warning, set `load_failed_ = true`, and refuse to overwrite `watch-history.tsv` on subsequent flushes (preventing silent data loss). Surface a one-shot warning toast in the UI.
2. **Strict `parse_watch_history(std::string_view content)` validation:**
   - Pre-reserves `result.reserve(std::min<size_t>(content.size() / 80, kMaxWatchHistoryEntries))`.
   - Skips empty lines, `#` comments, and lines exceeding `kMaxHistoryLineBytes = 8192` (incrementing `parse_lines_rejected`).
   - Strips optional trailing `\r` (CRLF compatibility).
   - Verifies `ec == std::errc{}` **and** `ptr == sv.data() + sv.size()` (no trailing garbage) for all four numeric fields (`position_sec`, `duration_sec`, `last_watched_at`, `w_flag`).
   - Verifies `std::isfinite(entry.position_sec) && entry.position_sec >= 0.0` and `std::isfinite(entry.duration_sec) && entry.duration_sec >= 0.0`.
   - Verifies `w_flag == 0 || w_flag == 1`.
   - Preserves `entry.watched = (w_flag != 0)` (authoritative on-disk completion flag; §1.3 #9).
   - On duplicate keys, keeps the entry with the higher `last_watched_at` (or later line on tie) instead of `emplace()` keeping the first line.
3. **Soft entry cap (`config.max_history_entries`, default `10000`):**
   - Before serializing, if `entries.size() > cap`, evict excess entries in **O(N)** using `std::nth_element`:
     - Partition non-in-progress entries before in-progress entries (`!e.is_in_progress(policy)`), then select the oldest by `last_watched_at` ascending. Active Continue Watching items are evicted only if in-progress items alone exceed `cap`.
4. **Deterministic, low-allocation serialization (`serialize_watch_history`):**
   - Sorts a `std::vector<const WatchHistoryMap::value_type*>` (pointer sort—zero key string copies) by `last_watched_at` descending, tie-break by key ascending.
   - Formats floats/ints using stack-allocated `std::to_chars` buffers with `out.reserve(entries.size() * 96)`.

### 5.4 Linearizable Multi-Instance Merge (`flock(2)` + Unique Temp Files, Fixes B17, H1)

To make concurrent `mpvx` instances completely safe against lost updates and `.tmp` file corruption:

1. **Harden `write_file_atomic()` (`src/fs_util.cpp`):**
   - Replace fixed `target + ".tmp"` with a collision-free sibling path: `<target>.<pid>.<atomic_seq>.tmp` opened with `O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC`.
   - On any write/fsync/rename failure, `unlink()` the unique temp path so no stale temp files leak.
2. **Advisory file lock (`ScopedFileLock` in `src/fs_util.hpp/.cpp`):**
   - Wraps `flock(fd, LOCK_EX | LOCK_NB)` on `watch-history.tsv.lock` with bounded backoff retry (e.g., up to 250 ms total on T3; never called on T0). If the lock cannot be acquired (e.g., broken remote FS), falls back cleanly with a warning without hanging shutdown.
3. **Delta-tracked merge on T3:**
   - `WatchHistoryStore` tracks (under `state_mutex_`):
     - `dirty_keys_` (`std::unordered_set<std::string>` modified since last flush)
     - `deleted_keys_` (`std::unordered_set<std::string>` explicitly reset/removed since last flush)
     - `cleared_at_sec_` (`int64_t` epoch seconds of last `clear_all()`, 0 if never)
     - `disk_stat_` (`dev`, `ino`, `size`, `mtime_ns` at last read/write)
   - On flush (on scanner thread T3):
     1. Snapshot `dirty_keys_`, `deleted_keys_`, `cleared_at_sec_`, and the dirty entries under `state_mutex_` (micro-lock, no I/O).
     2. Acquire `ScopedFileLock` on `watch-history.tsv.lock` (unlocked from `state_mutex_`).
     3. `stat(history_file_)`. If it differs from `disk_stat_` (another instance wrote since we last read/wrote):
        - Read and parse disk file into `disk_map`.
        - Merge: drop keys with `last_watched_at <= cleared_at_sec_` and keys in `deleted_keys_`; apply dirty entries where `mem.last_watched_at >= disk.last_watched_at`; apply soft cap eviction.
     4. Serialize and call `write_file_atomic(history_file_, serialized, /*durable=*/mode == FlushMode::Durable)`.
     5. Record updated `disk_stat_`, release `ScopedFileLock`, and commit merged state + clear flushed deltas under `state_mutex_` (preserving any *new* dirty/deleted keys added on another thread while disk I/O was in flight!).

### 5.5 Erasing on Reset & Single-Entry Removal (Fixes B15, G5)

- Split `mark_watched(path, bool watched)` semantics cleanly:
  - `mark_watched(path, true)`: sets `watched = true`, `position_sec = duration_sec`, `last_watched_at = now_sec`, adds key to `dirty_keys_`, removes from `deleted_keys_`.
  - `mark_watched(path, false)` (and `remove_watch_entry(path)`): **erases** the key from `watch_history_`, adds key to `deleted_keys_`, removes from `dirty_keys_`.
- Both schedule `FlushMode::Durable`, set `pending_rescan_ = true`, bump `nav_epoch_`, and invalidate any playback-captured thumbnail for that key (§6.4).

### 5.6 Clear-History Guard Against Paused Player Re-Insertion (Fixes B14)

- `WatchHistoryStore` exposes an atomic `uint64_t clear_epoch_`, incremented by `clear_all()`.
- The playback progress coordinator in `src/main.cpp` tracks `clear_epoch_at_last_advance_`:
  - `on_time_pos` updates `clear_epoch_at_last_advance_ = library->history_clear_epoch()` only when active playback actually advances (`std::abs(snap.position_sec - last_observed_pos_) >= 0.25` while `!player->is_paused()`).
  - `flush_progress_and_frame` skips `record_playback_progress()` if `clear_epoch_at_last_advance_ != library->history_clear_epoch()`.
  - Thus, clearing watch history while a video is paused in the Mini Player and then closing the window keeps `watch-history.tsv` empty; resuming playback afterward records normally again.

### 5.7 Progress Coalescing, Tiered Durability & Live-Stream Exclusion (Fixes B17, H4)

1. **Progress coalescing on `on_time_pos`:**
   - Do **not** lock `state_mutex_` at 60 Hz. Track `last_recorded_pos_` and `last_recorded_gen_` on the progress handler:
   - Only call `library->record_playback_progress(snap.canonical_key, snap.position_sec, snap.duration_sec)` when:
     - `snap.load_gen != last_recorded_gen_`, OR
     - `std::abs(snap.position_sec - last_recorded_pos_) >= 1.0`, OR
     - `snap.position_sec` crosses `watch_start_threshold_sec` or `watch_end_remaining_sec`.
   - Lifecycle flushes (`flush_progress_and_frame` on pause, seek-end, stop, minimize, EOF, shutdown) always bypass coalescing and record exact `snap.position_sec`.
2. **Tiered durability & storm-free flush throttling:**
   - Periodic background flushes: when `(now_ms - last_history_flush_ms_) >= config.history_flush_interval_ms`, immediately update `last_history_flush_ms_ = now_ms` under `state_mutex_` before notifying `cmd_cv_` with `FlushMode::NonDurable` (`durable = false` — atomic rename, zero `fsync()` stalls). This eliminates 10–60 Hz `cmd_cv_` storms when T3 is busy.
   - Lifecycle flushes (`pause`, `stop`, `EOF`, `mark_watched`, `remove_watch_entry`, `clear_watch_history`, `prune_missing_watch_history`, `shutdown()`): escalate pending flush mode to `FlushMode::Durable` (`durable = true` — full `fsync(fd)` + `fsync(dir)`).
3. **Live-stream exclusion:**
   - Both `on_time_pos` and `flush_progress_and_frame` check `snap.duration_sec > 0.0 && std::isfinite(snap.duration_sec)` before recording.

---

## 6. "Last Watched" Views, Hero & Live Thumbnails

### 6.1 Dedicated **History** (*Last Watched*) View vs **Recently Added** (Fixes G1)

Update `LibraryNavKind` / `PickerNavKind`:
```cpp
enum class LibraryNavKind : uint8_t {
    Home,
    ContinueWatching,
    History,   // NEW: all watched + in-progress items, sorted by last_watched_at desc
    Recent,    // existing: newest files by mtime_ns desc (sidebar label: "Recently Added")
    Folder,
    Playlist,
};
```

- **Sidebar order** (`ui/components/picker/sidebar.slint`):
  1. `Home` (`layout-grid.svg`)
  2. `Continue Watching` (`play.svg`)
  3. `History` (`history.svg` or `clock.svg`, accessible label `"Watch history"`)
  4. `Recently Added` (`clock.svg` or `sparkles.svg` / `calendar.svg`, previously `"Recent"`)
- **`History` view (`run_scan`):**
  - Reads entries from the immutable `WatchHistoryMap` snapshot where `w.watched || w.is_in_progress(policy)`.
  - Uses `std::partial_sort` to take the top `kHistoryViewLimit = 500` entries by `w.last_watched_at` descending (tie-break by key ascending), preventing 10,000-entry histories from triggering 10,000 `stat(2)` calls in one scan.
  - Checks `still_current()` (`epoch == nav_epoch_`) every 16 items so rapid sidebar switching aborts stale scans immediately.
  - Resolves each key via configured sources, then external/URL fallback (§6.2).
  - Applies `search_query_` filter if non-empty.
  - Queue rule (matches `ContinueWatching` and `Recent` in `playlists-queue-spec.md §3.1`): clicking an item builds a sibling queue of its own folder (or lone queue for URLs).
- **`Recent` (*Recently Added*) view:**
  - Keeps existing bounded walk (`5000` entries per root), sorting by `mtime_ns` descending with deterministic tie-breaker (`title`, `episode_code`, `raw_name`).

### 6.2 External Local Files & URLs in Continue Watching and History (Fixes G4)

In `continue_watching_items` (bounded to `kContinueWatchingHomeCap = 20` on `Home`, `kHistoryViewLimit = 500` on `ContinueWatching`) and `history_items` (`src/library.cpp`):
1. First attempt `src->visit_history_key(*key, ...)` across all configured `sources_` (local roots and Drive sources).
2. If no configured source claimed `*key`:
   - **External local file (`key.starts_with('/')`):**
     - Check `LocalSource::visit_file(*key, ...)`:
       - If the file exists on disk, build a `ScannedVideoItem` using `build_video_item`. Appears in both **Continue Watching** (if `is_in_progress(policy)`) and **History**.
       - If the file is missing on disk: omit from **Continue Watching**; in **History**, emit an unavailable card (`unavailable = true`, `unavailable_reason = "File not found"`, title from `normalize_video_title(filename)`) so the user can inspect and remove it.
   - **URL (`key.find("://") != npos && !key.starts_with("gdrive:")`):**
     - Synthesize a `ScannedVideoItem` with `path = *key`, `title = *key`, `duration_sec = w.duration_sec`, `position_sec = w.position_sec`, `progress = w.progress()`, `resumable = resume_enabled && w.is_in_progress(policy)`, `watched = w.watched`, `last_watched_at = w.last_watched_at`. Appears in **Continue Watching** (if `is_in_progress(policy)`) and **History**.

### 6.3 `HeroStage` & `VideoCard` Gating & Pinning Rules (Fixes B6, B11)

1. **`ui/components/picker/hero-stage.slint`:**
   - Replace `property <bool> resumable: root.entry.progress >= 0.05 && ...` with `property <bool> resumable: root.entry.resumable;` (precomputed in C++).
   - Gate the hero progress bar on `if root.resumable : Rectangle { ... }` (not `root.entry.progress > 0.0 && root.entry.progress < 0.95`).
   - Gate the secondary `"Play from start"` button on `if root.resumable : HeroButton { ... }` (not `root.entry.progress > 0.0`).
     - When `resumable == true`: primary button is `"Resume · <X left>"`, secondary button is `"Play from start"`.
     - When `resumable == false` (unwatched, completed, or `playback.resume == false`): primary button is `"Play"`, no duplicate secondary button.
2. **`ui/components/picker/video-card.slint`:**
   - Replace `property <bool> resumable: ...` with `root.entry.resumable`.
   - Watched checkmark gated on `if root.entry.watched` (no `|| root.entry.progress >= 0.95`).
   - Progress bar gated on `if root.entry.resumable || root.entry.watched` (no misleading 1% bar on non-resumable items).
3. **`PickerUiController::choose_hero` (`src/main.cpp`):**
   - Reset `hero_pinned_key_ = 0` whenever:
     - `clear_watch_history` is invoked,
     - `mark_watched` / `remove_watch_entry` targets the currently pinned hero,
     - `start_playback` advances to a different video while in the Mini Player (`keep_surface == true`).
   - In `choose_hero()`, if `hero_pinned_key_ != 0` was originally picked from `continue_watching` and is no longer `resumable`, unpin it so the next most-recently-watched in-progress video takes over.

### 6.4 Safe Live Playback Frame Capture & Artwork Preservation (Fixes B7)

1. **Config & in-progress guard:** `flush_progress_and_frame` only calls `library->save_playback_frame(path, frame)` when:
   - `config.library.capture_playback_frames` is `true`, AND
   - `config.library.record_watch_history` is `true`, AND
   - `is_watch_position_past_start(pos, dur, policy) && !is_watch_position_completed(pos, dur, policy)` (never at `0:01` or after completion).
2. **Artwork preservation:**
   - Define explicit flag constants in `include/mpvx/library.hpp` for `MediaIndexRecord::flags`:
     - `kIndexFlagHasThumb = 1u << 0` (`0x1`, existing)
     - `kIndexFlagArtworkCover = 1u << 1` (`0x2`, set when thumbnail came from embedded container cover art or a sidecar poster image)
     - `kIndexFlagPlaybackFrame = 1u << 2` (`0x4`, set by `process_captured_frame()`)
   - `process_captured_frame()` checks `media_index_[cache_key].flags`: if `kIndexFlagArtworkCover` is set, **skip overwriting `.mpxt` and `.mpxh`** so embedded covers and poster sidecars are never destroyed.
3. **Revert on watched / reset:**
   - When `mark_watched(path, true)`, `record_playback_completed(path, dur)`, or `remove_watch_entry(path)` runs, if `media_index_[cache_key].flags & kIndexFlagPlaybackFrame` is set:
     - Clear `kIndexFlagHasThumb | kIndexFlagPlaybackFrame`, remove `.mpxt` and `.mpxh` from `thumb_dir_`, evict `cache_key` from `l1_pixels_`, and allow the next scan to regenerate the clean 10% thumbnail.

### 6.5 Live Library Refresh Triggers During Mini Player Playback (Fixes B11)

Call `library_->request_refresh()` whenever watch state changes while `view_mode == AppViewMode::Picker`:
- `MiniPlayerController::minimize()` (after `flush_progress_and_frame(true)`),
- `on_stop_clicked` (after `flush_progress_and_frame(true)`),
- `callbacks.on_eof_reached` (after `record_playback_completed()`),
- `start_playback` when `opts.keep_surface == true` (Autoplay / Next / Prev in Mini Player, after flushing the previous video's progress).

### 6.6 Sort Pill Visibility on Fixed-Order Views (Fixes B12)

In `ui/app-window.slint`:
```slint
sort-hidden: root.active-nav-kind == PickerNavKind.Playlist
          || root.active-nav-kind == PickerNavKind.ContinueWatching
          || root.active-nav-kind == PickerNavKind.History
          || root.active-nav-kind == PickerNavKind.Recent;
```
Sort remains active on `Home` (for direct videos and folder shelves) and `Folder` views, where `run_scan()` actually applies `sort_mode`.

---

## 7. Context Menu & History Management UI

### 7.1 Card Context Menu (`ui/components/picker/video-picker.slint`, Fixes G3, G5)

Update the watch-state items in the card context menu:
- **Show when `!context-entry.watched`:** `"Mark as watched"` → `mark-watched(path, true)`.
- **Show when `context-entry.watched || context-entry.resumable`:** `"Reset watch progress"` (or `"Remove from Continue Watching"` when in `ContinueWatching`) → `mark-watched(path, false)` (which erases the entry, §5.5).
- **Show when `active-nav-kind == PickerNavKind.History`:** `"Remove from history"` → `mark-watched(path, false)` (replaces `"Reset watch progress"` in `History` view for clarity, and works on unavailable/missing local cards too).
- Compute popup height dynamically from the actual visible item count (replacing the hardcoded `(root.context-in-playlist ? 10 : 6) * 36px`).

### 7.2 Settings → Library: Watch History Controls & Prune Missing Files (Fixes G5, H5)

In `include/mpvx/config.hpp` (`LibraryConfig`) and `src/app/settings_controller.cpp`:
- Group the watch-history settings under `=cfg::group("Watch history")`:
  - `Save watch history` (`record_watch_history`)
  - `Update thumbnails during playback` (`capture_playback_frames`)
  - `History limit` (`max_history_entries`)
  - `Progress save interval` (`history_flush_interval_s`)
  - `Prune missing history` (`prune_missing_watch_history` action)
  - `Clear watch history` (`clear_watch_history` danger action)
- `"Prune missing history"` runs `LibraryService::prune_missing_watch_history(on_done)` on scanner thread T3:
  - Erases entries whose local path (starting with `/`) no longer exists on disk (Drive entries and URLs are untouched).
  - Flushes `watch-history.tsv` with `FlushMode::Durable`, rescans if any entries were removed, and invokes `on_done(removed_count)` via `slint::invoke_from_event_loop` to show a toast: `"Removed N missing entries from watch history."` (or `"No missing entries found."`).

---

## 8. Architecture, Performance Budgets & Code-Level Contracts

### 8.1 Public API & Module Changes

| File | Addition / Change |
| :--- | :--- |
| `include/mpvx/watch_history.hpp` *(new)* | `WatchThresholdPolicy`, `WatchHistoryConfig`, `WatchHistoryEntry`, `TransparentStringHash`, `WatchHistoryMap`, `FlushMode`, `RecordOutcome`, `WatchHistoryStats`, `WatchHistoryStore`, pure threshold helpers, `parse_watch_history()`, `serialize_watch_history()`. |
| `src/watch_history.cpp` *(new)* | Implementation of `WatchHistoryStore`, strict single-pass TSV parser, O(N) soft-cap eviction, deterministic pointer-sorted serializer, `flock(2)` multi-instance merge. |
| `include/mpvx/library.hpp` | Includes `watch_history.hpp`; `LibraryNavKind::History`; `ScannedVideoItem::resumable`; `LibraryService::set_watch_history_config()`, `record_playback_completed()`, `remove_watch_entry()`, `prune_missing_watch_history()`, `history_clear_epoch()`; `MediaIndexRecord` flag constants (`kIndexFlagHasThumb`, `kIndexFlagArtworkCover`, `kIndexFlagPlaybackFrame`). |
| `include/mpvx/player.hpp` | `PlaybackProgressSnapshot` struct (with `canonical_key` & `load_gen`); `Player::progress_snapshot() const`. |
| `include/mpvx/config.hpp` | New reflected fields in `PlaybackConfig` (`resume_rewind_s`, `resume_start_pct`, `resume_start_cap_s`, `watched_end_pct`, `watched_end_cap_s`) and `LibraryConfig` (`record_watch_history`, `capture_playback_frames`, `max_history_entries`, `history_flush_interval_s`, `prune_missing_watch_history`). |
| `src/fs_util.hpp/.cpp` | `canonicalize_local_path(std::string_view)`; `ScopedFileLock` (`flock(2)` RAII wrapper); PID-unique `O_EXCL` temp files in `write_file_atomic()`. |
| `src/local_source.cpp` | `canonical_root_` stored once; zero-syscall child key derivation in `history_key()`; canonical `contains()` / `visit_history_key()`. |
| `src/app/config_bridge.cpp` & `settings_controller.cpp` | Live `WatchHistoryConfig` bridge from `ConfigStore` to `LibraryService`; `"Prune missing history"` action handler. |
| `ui/theme.slint` | `PickerNavKind::History`; `VideoEntry::resumable: bool`. |
| `ui/components/picker/hero-stage.slint` | Use `root.entry.resumable` for `resumable`, progress bar, and `"Play from start"` button. |
| `ui/components/picker/video-card.slint` | Use `root.entry.resumable` and `root.entry.watched` directly. |
| `ui/components/picker/sidebar.slint` | Add `History` row; relabel `Recent` → `Recently Added`. |
| `ui/components/picker/video-picker.slint` | Context menu items for in-progress reset & History removal; dynamic menu height. |
| `ui/app-window.slint` | Update `sort-hidden` for fixed-order views. |

### 8.2 Threading, Lock Ordering & Zero-Contention Data Flow

- **`Player`:** `mutex_` is a leaf lock (never held across `mpv_command_async`, `canonicalize_local_path()`, or callbacks). `progress_snapshot()` copies strings and guarded scalars under `mutex_` in O(1).
- **`LibraryService` & `WatchHistoryStore`:**
  - Lock order remains strictly `cmd_mutex_` → `state_mutex_` → `queue_mutex_` → `outbox_mutex_` (never inverted).
  - Disk I/O (`flock`, `stat`, `read`, `write_file_atomic`, `fsync`) runs **exclusively on scanner thread T3** and **never while holding `state_mutex_`** (snapshot deltas under `state_mutex_`, perform locked file I/O unlocked, commit merged map under `state_mutex_`).
  - `run_scan()` and `run_queue_job()` obtain an immutable `std::shared_ptr<const WatchHistoryMap>` under `state_mutex_` in O(1) without blocking playback progress updates.

### 8.3 Performance Budgets & SLOs

| Operation | Target Budget (Release, Linux x86_64) | Allocation / Syscall Constraint |
| :--- | :--- | :--- |
| `Player::progress_snapshot()` | `< 500 ns` p99 | 0 syscalls |
| Coalesced `on_time_pos` steady-state tick | `< 1 µs` p99 | 0 syscalls, 0 heap allocations |
| `WatchHistoryStore::record_progress()` (hit) | `< 1 µs` p99 | 0 syscalls, 0 heap allocations |
| `WatchHistoryStore::snapshot()` (unmodified) | `< 100 ns` p99 | O(1) `shared_ptr` copy, 0 allocations |
| `parse_watch_history()` (10,000 entries, ~1 MiB) | `< 15 ms` | Single-pass `from_chars`, pre-reserved map |
| `serialize_watch_history()` (10,000 entries) | `< 10 ms` | Pointer sort, pre-reserved string, `to_chars` |
| `History` view scan (10,000 entries in store) | `< 25 ms` (bounded to top 500) | `partial_sort` + `still_current()` check every 16 items |
| Periodic background flush on T3 | `< 15 ms` | `durable = false` (zero `fsync` stalls) |

### 8.4 Observability & Diagnostic Counters

`WatchHistoryStats` (atomic counters in `WatchHistoryStore`, readable via `stats()` for unit tests and debug diagnostics):
- `flushes_durable` / `flushes_nondurable`
- `multi_instance_merges`
- `parse_lines_rejected`
- `evictions_performed`
- `load_failed` (bool)

---

## 9. Verification, Fuzzing & Performance Test Plan

### 9.1 Unit, Property & Concurrency Tests (`tests/test_watch_history.cpp`, `tests/test_library.cpp`, `tests/test_player.cpp`, `tests/test_config.cpp`)

| Test Suite | Test Case | Verifies |
| :--- | :--- | :--- |
| `test_watch_history.cpp` | **Hybrid threshold matrix & policy invariants** | §3.1, B9, G2: durations `0s, 1s, 10s, 60s, 20m, 40m, 2h, 10h` across default & custom `WatchThresholdPolicy` (including `cap == 0` uncapped mode); `start < dur - end` invariant; `float` boundary agreement with `resumable`. |
| `test_watch_history.cpp` | **Brief open `< start_threshold` preserves prior state** | §3.2, B3: existing 40% entry survives `record_progress(key, 10.0, 3600.0)`; existing `watched` entry keeps `position_sec` and `last_watched_at`; brand-new video at `10.0 s` creates no entry; rewatch past start clears `watched`. |
| `test_watch_history.cpp` | **Resume rewind & privacy pause (`record_watch_history = false`)** | §3.3, §3.4, H5: `effective_resume_position(rewind_s)` clamps at `0.0`; disabling `record_watch_history` ignores progress and EOF without deleting existing entries. |
| `test_watch_history.cpp` | **Strict parser, circuit breaker & soft-cap eviction** | §5.3, B5, B16: 2 MiB file loads cleanly; `> 16 MiB` sets `load_failed_` and refuses to overwrite disk; rejects `nan`/`inf`/negatives/trailing garbage/overlong lines/bad `w_flag`; keeps latest duplicate; `w_flag` preserved across policy changes; O(N) eviction preserves in-progress items over older watched items. |
| `test_watch_history.cpp` | **Multi-instance concurrent merge & `.tmp` isolation** | §5.4, B17, H1: two `WatchHistoryStore` / `LibraryService` instances sharing a state dir concurrently record/delete/clear different entries and flush under `flock`; zero lost updates, zero `.tmp` collisions, zero leaked temp files. |
| `test_watch_history.cpp` | **CoW snapshot immutability & zero-copy reuse** | §5.1, H2: repeated `snapshot()` calls without mutation return the exact same `shared_ptr` address; mutation publishes a new snapshot without mutating previously handed-out snapshots. |
| `test_library.cpp` | **Authoritative EOF, erase-on-reset & clear-history guard** | §3.3, §5.5, §5.6, B4, B14, B15: short clip `< 95%` marked watched on EOF; `mark_watched(path, false)` erases entry; clear-history + paused shutdown does not re-insert; resuming after clear records again. |
| `test_library.cpp` | **Symlinked local path canonicalization & load migration** | §5.2, B13: symlinked and real paths resolve to one key, migrate legacy duplicate entries on load, and pass `LocalSource::contains()` / `visit_history_key()`. |
| `test_library.cpp` | **History view ordering, external/URL resolution & prune missing** | §6.1, §6.2, §7.2, G1, G4, G5: `History` sorted by `last_watched_at` desc; external existing local file appears in CW + History; missing local file omitted from CW and shown unavailable in History; URL appears in CW + History; `prune_missing_watch_history` removes only missing local paths. |
| `test_library.cpp` | **Live playback frame capture guard & artwork preservation** | §6.4, B7: `save_playback_frame` skipped when `< start_threshold`, completed, `capture_playback_frames == false`, or `kIndexFlagArtworkCover` set; reverts `.mpxt`/`.mpxh` on watched/reset. |
| `test_player.cpp` | **Atomic `progress_snapshot()` stress under rapid `load_file` switching** | §4.1, B1: multi-threaded TSan stress-switching between file A and file B never attributes A's position/duration to B's `canonical_key` or `load_gen`. |
| `test_player.cpp` | **Superseded `PLAYBACK_RESTART`/`FILE_LOADED`, `loop-file`, yt-dlp playlist** | §4.2, §4.3, §4.4, B2, B8, B10: replaced file events ignored; resumed video with `LoopMode::File` loops to `0:00`; `playlist_count > 1` records under item `effective_path_`. |
| `test_config.cpp` | **TOML round-trip, range clamping & live policy propagation** | §3.4, H5: all new `[playback]` and `[library]` watch-history keys parse, serialize, validate/clamp, reset to default, and hot-reload into `LibraryService`. |

### 9.2 Fuzz Testing (`tests/fuzz/fuzz_watch_history.cpp`)

Add a dedicated fuzz target in `tests/fuzz/CMakeLists.txt` (linking only `mpvx_core`, matching `mpvx_fuzz_playlist_parse`):
- Target: `mpvx_fuzz_watch_history` + CTest `fuzz_watch_history_smoke` (`--iterations 100000 --seed 1 --max-len 8192`).
- Seed corpus: `tests/fuzz/corpus/watch_history/` (valid TSV, comments, CRLF, escaped tabs/newlines, duplicates, malformed numbers, `nan`/`inf`, `gdrive:` keys, URLs, long lines).
- Invariants asserted on every input:
  1. `parse_watch_history(data)` never crashes, hangs, or produces empty keys, negative/non-finite `position_sec` or `duration_sec`.
  2. Round-trip idempotence: `parse_watch_history(serialize_watch_history(m)) == m`.
  3. `unescape_tsv_field(escape_tsv_field(s)) == s` for arbitrary byte slices.
  4. `canonicalize_local_path(s)` never throws on arbitrary bytes (including embedded NULs and `..` traversal).

### 9.3 Headless Slint UI Tests (`tests/test_picker_ui.cpp`, `tests/test_glass_ui.cpp`, `tests/test_settings_ui.cpp`)

- `HeroStage`: when `resumable == false` (`progress == 0.02`, `watched == true`, or `playback.resume == false`), only `"Play"` renders (no `"Play from start"`, no progress bar); when `resumable == true`, both `"Resume · …"` and `"Play from start"` render.
- `VideoCard`: watched checkmark gated strictly on `watched`; progress bar hidden on non-resumable `< start_threshold` entries.
- Context menu: in-progress card exposes `"Mark as watched"` and `"Reset watch progress"`; `History` view exposes `"Remove from history"` (including on unavailable cards); dynamic menu height matches visible items.
- Sidebar & Sort pill: displays `History` and `Recently Added`; selecting `History`, `ContinueWatching`, or `Recent` hides the Sort pill (`sort-hidden == true`).
- Active Mini Player click: clicking the currently playing video expands the Mini Player without re-invoking `load_file` (and seeks to `0:00` when `resume == false`).
- Settings → Playback & Library: new resume/watch-history controls render, persist, reset to default, and `"Prune missing history"` triggers the action and toast.

### 9.4 Performance Benchmarks & Sanitizer Matrix

- **Micro-benchmarks (`tests/test_watch_history.cpp`, tagged `[watch_history][perf]`):**
  - 10,000-entry `parse_watch_history()` and `serialize_watch_history()` wall-clock verification against §8.3 budgets.
  - 100,000 steady-state `record_progress()` calls verifying O(1) lookup latency.
  - 10,000-entry `History` view scan in `LibraryService` verifying bounded `stat()` count (`<= kHistoryViewLimit`) and rapid `nav_epoch_` cancellation.
- **Sanitizer & Build Matrix:**
  - `dev-debug` & `dev-release` (`MPVX_ENABLE_CLOUD=ON` and `OFF`).
  - `dev-sanitize` (ASan + UBSan) — all unit, UI, and fuzz smoke tests green.
  - TSan run on `test_player` and `test_watch_history` concurrency tests — zero data races.
  - `scripts/lint-ui.py` clean.

---

## 10. Phased Implementation Plan

### Phase 1 — Domain Store, Core Correctness & Persistence Hardening (B1–B5, B8–B10, B13–B17, G2, H1–H4)
1. Create `include/mpvx/watch_history.hpp` and `src/watch_history.cpp` (`WatchThresholdPolicy`, `WatchHistoryStore`, heterogeneous map, CoW snapshots, strict parser, O(N) eviction, deterministic serializer, diagnostic counters).
2. Harden `src/fs_util.hpp/.cpp` with `canonicalize_local_path()`, `ScopedFileLock` (`flock(2)`), and PID-unique `O_EXCL` temp files in `write_file_atomic()`.
3. Wire `WatchHistoryStore` into `LibraryService` (zero-syscall `LocalSource::history_key()`, bounded canonical cache, tiered durability, flush storm fix, `record_playback_completed()`, `remove_watch_entry()`, `prune_missing_watch_history()`, clear-history epoch guard).
4. Harden `Player` with `PlaybackProgressSnapshot` (pre-canonicalized key + `load_gen`), superseded-load guards on `FILE_LOADED` / `PLAYBACK_RESTART`, `start=none` reset after resume/fallback seek, and yt-dlp multi-item `effective_path_`.
5. Add `tests/test_watch_history.cpp`, `tests/fuzz/fuzz_watch_history.cpp`, and Phase 1 `test_library.cpp` / `test_player.cpp` tests.
6. **Exit criteria:** all Phase 1 Catch2 tests and `fuzz_watch_history_smoke` pass under ASan/UBSan and TSan; §8.3 perf budgets met.

### Phase 2 — User Configurability, Hero, Thumbnails & Mini Player Sync (B6, B7, B11, B12, G6, H5)
1. Add reflected `[playback]` and `[library]` watch-history fields to `include/mpvx/config.hpp` and wire live `WatchHistoryConfig` updates through `config_bridge.cpp` and `SettingsController`.
2. Wire precomputed `VideoEntry::resumable` into `HeroStage`, `VideoCard`, and `focus_activate()`; fix `HeroStage` gating and `choose_hero()` unpinning.
3. Guard `save_playback_frame()` with `capture_playback_frames`, `record_watch_history`, `is_in_progress(policy)`, and `kIndexFlagArtworkCover`; invalidate playback-captured frames on watched/reset.
4. Add coalesced `on_time_pos` progress tracking, picker refresh triggers during Mini Player lifecycle, expand-on-click for active Mini Player video, and `sort-hidden` on fixed-order views.
5. **Exit criteria:** `test_config`, `test_picker_ui`, `test_glass_ui`, and `test_settings_ui` pass; `scripts/lint-ui.py` clean.

### Phase 3 — Watch History View, External/URL Visibility & Management UI (G1, G3, G4, G5)
1. Add `LibraryNavKind::History` (*History*) with bounded `kHistoryViewLimit` resolution + epoch cancellation, and relabel `Recent` → *Recently Added*.
2. Add external local file and URL resolution in Continue Watching and History (with unavailable cards for missing local files in History).
3. Add `"Reset watch progress"` for in-progress cards, `"Remove from history"` in History view (with dynamic context menu height), and `"Prune missing history"` action in Settings → Library.
4. **Exit criteria:** full `ctest` suite green with both `MPVX_ENABLE_CLOUD=ON` and `OFF`, fuzz smoke tests green, perf benchmarks within §8.3 budgets, and `scripts/lint-ui.py` clean.
