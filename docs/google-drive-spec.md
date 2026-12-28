# Google Drive (Bring-Your-Own OAuth Client) — Streaming, Library Roots & Save-to-Drive — Technical Specification

> **Document Status:** `IMPLEMENTED` (pending the P0 live-Google checks of §13 and the manual QA of §12.5; see §14 and §16)  
> **Related Specs:** [Video Picker UI Spec](video-picker-ui-spec.md) · [Configuration UI Spec](configuration-ui-spec.md) · [Glass Visual Language UI Spec](glass-visual-language-ui-spec.md) · [Main Media Controls UI Spec](main-media-controls-ui-spec.md)  
> **Target Toolchain & Dependencies:** C++26 with static reflection (GCC `16.2.1`, `-std=c++26 -freflection`), Slint `1.19.0`, `libmpv` 2.5 (`MPV_CLIENT_API_VERSION 2.5`), `libsystemd` (sd-bus, already optional). **New:** `libcurl` ≥ 8 (system), **glaze 9.1.0** (header-only, CPM). **Runtime, optional:** `yt-dlp`, `ffmpeg`.

> **Since 2026-12-28, Google Drive isn't a part of mpvx.** It is the optional plugin in [plugins/gdrive/](../plugins/gdrive/) ([Plugin System Spec §13](plugin-system-spec.md)). This document describes the built-in version that it replaced; what it says about Google, accounts and transfers still applies.

This specification adds **Google Drive** to **mpvx**. Users bring their own Google Cloud OAuth client. They can connect **any number of Google accounts**, add Drive folders as **library roots next to local folders**, **stream** Drive videos straight into mpv with full seeking, and **save** online videos resolved by `yt-dlp` **straight into Drive**.

Video bytes go only between the user's machine and Google. mpvx has no server, ships no client secret, and never sees anyone else's data.

It changes:
- `LibraryConfig::root` (a single `std::filesystem::path`, [include/mpvx/config.hpp](../include/mpvx/config.hpp)) becomes `roots`, a list of root URIs (§6.1).
- The scanner in [src/library.cpp](../src/library.cpp) (`directory_iterator` at L3041–L3212) moves behind a `LibrarySource` interface (§6.2).
- Watch-history keys for Drive items become `gdrive:<fileId>` (§6.8). Local keys are unchanged.

---

## 1. Goals & Non-Goals

### 1.1 Goals
1. **Bring your own client.** The user creates a Desktop-app OAuth client in their own Google Cloud project. mpvx guides them through it (§4.1) and imports the downloaded `client_secret_*.json` in one step. mpvx never ships, embeds or proxies credentials.
2. **Multiple accounts from day one.** Accounts are first-class (§4.2). Every Drive URI, library root, token and transfer names its account. Accounts fail independently: one account needing sign-in never affects another.
3. **Playback as if local.** Drive videos open through a native libmpv stream protocol (`gdrive://`, §5). They support any codec mpv supports, byte-range seeking, and token refresh with no visible interruption. mpv never sees a token.
4. **Drive is just another library root.** Drive folders sit next to local folders in the sidebar, shelves, Continue Watching and Recent (§6). Drive metadata supplies duration, resolution and thumbnails without downloading video bytes.
5. **Save to Drive.** Any URL `yt-dlp` can resolve, including what is playing right now, can be saved into Drive (§7). Transfers resume across network failures and app restarts. Single-file formats stream straight through with no disk use.
6. **Never block the GUI.** T0 does no network I/O, no D-Bus secret calls and no process spawning. The [Video Picker spec §9](video-picker-ui-spec.md) invariants extend to the new threads (§3.2).
7. **Least privilege, no leaks.** By default an account grants `drive.readonly` plus `drive.file`. Tokens live only in the Secret Service and in memory. Nothing secret reaches logs, mpv properties, watch-later files or `config.toml`.

### 1.2 Non-Goals (v1)
- A shared mpvx OAuth client, or Google verification of one. This is never planned: BYO is the design (§1.3, decision 1).
- Google's transcoded web-player streams (undocumented `videoplayback` URLs). mpvx always plays the original file.
- Editing, renaming or deleting Drive files. The only Drive writes are new files from Save to Drive, plus the `mpvx` folder (§7.8).
- Uploading local files. The transfer queue is designed to accept a local source later (§15).
- Clip to Drive (`dump-cache` of an A-B range) and offline pinning. Both are v2 (§15).
- Device-code sign-in. Google limits it to `drive.file` and `drive.appdata`, which cannot browse an existing library (§2.4).
- Push notifications (`changes.watch`). They need a public HTTPS webhook. Polling with `changes.list` is used instead (§6.4).
- Flatpak packaging. The Secret portal path is v2 (§15).

### 1.3 Resolved Decisions (2026-11-22)

| # | Question | Decision | Where specified |
| :--- | :--- | :--- | :--- |
| 1 | Whose OAuth client? | **The user's own (BYO), Desktop-app type.** `drive.readonly` is a *restricted* scope, so a shared client would need Google's yearly paid security assessment. BYO keeps API quotas per user and keeps secrets out of a GPL repository. | §4.1 |
| 2 | Accounts | **Multiple from day one.** OAuth clients and accounts are separate lists, and each account references a client. | §4.2 |
| 3 | Source for "Save to Drive" | **`yt-dlp`.** A Drive link uses a server-side `files.copy` instead. | §7 |
| 4 | JSON library | **glaze 9.1.0, using its C++26 P2996 backend.** This deliberately departs from the "no JSON library" rule in [Configuration UI Spec §2.4](configuration-ui-spec.md), which was about one small local file. Here JSON comes from the network in many evolving shapes (Drive, OAuth, `yt-dlp`), and mpvx also writes it (upload metadata, transfer records). Parse speed doesn't matter because every payload sits behind a network round trip. glaze reads and writes symmetrically, ignores unknown keys when asked, and was probed working on our compiler (§2.1). | §2.1, §9.2 |
| 5 | JSON ↔ C++ name mapping | **Wire DTOs.** Structs in `src/cloud/wire/` use the exact JSON member names (`mimeType`, `nextPageToken`) and are converted to snake_case domain types in one place. There is no renaming machinery, so the design doesn't depend on library annotation support, which still differs between GCC 16 and clang-p2996. | §9.2 |
| 6 | Where Drive appears in the library | **Library roots next to local folders.** `roots` is one list of URIs. | §6 |
| 7 | How mpv reads Drive bytes | **`mpv_stream_cb_add_ro("gdrive", …)`.** mpvx serves read, seek, size and cancel itself through windowed HTTP range requests. Rejected: `http-header-fields` and a loopback proxy (§2.4). | §5 |
| 8 | Scopes | **`drive.readonly` + `drive.file`** by default. Saving into an arbitrary user folder may need the full `drive` scope. That is an opt-in, per-account upgrade, pending P0 verification of how `drive.file` treats parent folders (§13 P0-V6). | §4.3, §7.8 |
| 9 | Token storage | **Freedesktop Secret Service over sd-bus.** mpvx already links sd-bus, so libsecret is not needed. If no Secret Service is running, a `0600` file is used, with a visible warning. The Desktop client secret is stored in the keyring too, so it never ends up in dotfiles that get pushed to GitHub, where secret scanning flags it. | §4.6 |
| 10 | HTTP client | **libcurl** (system package; HTTP/2, thread-safe). A `curl_multi` loop runs on T6, and each stream and transfer uses its own easy handles. | §3.2, §9.1 |
| 11 | Building the Drive tree | **Two flat paginated queries per corpus** (all folders, all candidate videos). The tree is built locally from `parents`, then kept current with `changes.list`. There are no per-folder API calls. | §6.3, §6.4 |
| 12 | Watch-history key for Drive items | **`gdrive:<fileId>`**, without the account. A file shared between two connected accounts keeps one position. | §6.8 |
| 13 | Saving formats that need merging (separate video + audio, HLS, DASH) | **Staged.** `yt-dlp` downloads and merges into a staging directory, then the result is uploaded with resumption. Rejected: piping ffmpeg output into the upload, because nothing can resume it and the uploaded file has no seek index (§2.4). | §7.5 |
| 14 | Account and transfer persistence | **JSON files in `$XDG_STATE_HOME/mpvx/`** (`cloud-accounts.json`, `transfers.json`), written by glaze with the same atomic-write helper as `state.toml`. Preferences go in `config.toml`'s `[cloud]` table. | §4.2, §7.10, §8 |

---

## 2. Evidence (Toolchain & Platform Probes)

Every local capability this spec depends on was compiled or queried on the project machine before it went into the design.

- **Machine / toolchain:** Fedora 45, `g++ (GCC) 16.2.1 20261029`, `libmpv` 2.5 from `.deps/libmpv` (mpv `v0.41.0`), `libcurl` 8.21.0, `yt-dlp` 2026.10.21.
- **Recorded:** 2026-11-22.
- **Not probed:** live Google endpoints, because the probe environment had no credentials. Drive API and OAuth behaviour in this spec comes from Google's documentation. The P0 spike (§13) checks each such claim against a real account before P1 starts (items `P0-V1`–`P0-V8`).

### 2.1 glaze 9.1.0 (commit `fc0b48a`, 2026-11-19)

| Capability | Probe | Result | Consequence for this spec |
| :--- | :--- | :--- | :--- |
| P2996 backend selected automatically | `static_assert(GLZ_REFLECTION26 == 1)` under `-std=c++26 -freflection` | ✅ Detected from `__cpp_impl_reflection`, so no CMake option is needed | glaze uses the standard reflection mpvx already requires. |
| Lenient read of a real `files.list` shape | `glz::read<glz::opts{.error_on_unknown_keys = false}>` into `wire::FileList` (nested `optional<VideoMediaMetadata>`, `vector<string> parents`, extra `kind`/`capabilities` keys) | ✅ 2 files, `1920×1080`, `durationMillis="1440000"`, missing nested object read as `nullopt` | DTOs list only the fields mpvx uses. |
| Default options | `glz::read_json` on the same payload | ✅ **Rejects** unknown keys | Every read must use the shared `cloud::kWireRead` options constant (§9.2). A test checks that no plain `read_json` call exists. |
| Type mismatch | `{"files":[{"id":1}]}` | ✅ Rejected | Malformed responses produce typed errors, never half-filled structs. |
| P3394 annotation on a DTO member | `[[=Tag{"…"}]] std::optional<…> videoMediaMetadata;` | ✅ Compiles and reads normally | Wire DTOs may carry mpvx annotations later (for example `=redact{}` for logging, §10). |
| Writing | `glz::write_json(UploadMeta{"a \"b\".mkv", …})` | ✅ `{"name":"a \"b\".mkv",…}` with correct escaping | Upload metadata and transfer records are written by glaze. |
| Compile cost | One TU, `-O2` | ⚠️ **7.75 s, 657 MB peak RSS** | glaze is included **only** from `src/cloud/*.cpp`, never from a header (§9.2). |

### 2.2 libmpv, mpv & desktop services

| Capability | Probe | Result | Consequence |
| :--- | :--- | :--- | :--- |
| `mpv_stream_cb_add_ro` with `cancel_fn` | `.deps/libmpv/include/mpv/stream_cb.h:189` (`since API 1.106`) | ✅ Available in API 2.5 | `gdrive://` can abort a blocked read when the user seeks or stops (§5.5). |
| mpv's ytdl hook exposes its yt-dlp result | `strings libmpv.so.2.5.0` → `mp.set_property_native("user-data/mpv/ytdl/json-subprocess-result", result)` | ✅ Present in mpv 0.41 | Saving what is playing reuses mpv's own resolution, with no second extractor run (§7.2). |
| Separate mpv handles for thumbnails | `src/library.cpp:1013` `mpv_create()` | ✅ Confirmed | `gdrive` must be registered on **every** handle mpvx creates, not just the player's (§5.1). |
| Secret Service on the session bus | `busctl --user list` → `org.freedesktop.secrets` (oo7-daemon) | ✅ | Tokens are stored with plain sd-bus calls (§4.6). |
| libsecret | `pkg-config libsecret-1` | ❌ Not installed | Confirms decision 9: no libsecret dependency. |
| Portal `OpenURI` | Introspect `org.freedesktop.portal.Desktop` | ✅ `OpenURI(ssa{sv})` | The browser for sign-in, and "Open in Drive", go through the portal, with `xdg-open` as fallback (§4.3). |

### 2.3 libcurl & yt-dlp

| Capability | Probe | Result | Consequence |
| :--- | :--- | :--- | :--- |
| libcurl features | `curl -V` | ✅ 8.21.0: `HTTP2 HTTP3 threadsafe AsynchDNS`, OpenSSL 4.0.3. `libcurl-devel` installed | One multiplexed HTTP/2 connection to `googleapis.com` per account (§5.3). |
| yt-dlp flags | `yt-dlp --help` | ✅ `-J`, `--flat-playlist`, `--no-playlist`, `--newline`, `--progress-template`, `--merge-output-format`, `--embed-thumbnail`, `--write-thumbnail`, `--convert-thumbnails`, `-c/--continue`, `-P/--paths`, `--embed-subs`, `--print-to-file`, `--cookies-from-browser` | The staged pipeline (§7.5) uses only these flags. |
| ffmpeg | `which ffmpeg` | ✅ | yt-dlp can merge formats. If ffmpeg is missing, Save offers only single-file formats (§7.4). |

### 2.4 Rejected Alternatives

| Alternative | Why rejected |
| :--- | :--- |
| **simdjson** (reflection backend: `simdjson::from<T>`, `to_json`) | The fastest parser, but speed buys nothing behind the network. Its writing path and field-level annotations are newer and still settling. glaze passed every probe in §2.1. simdjson's longer OSS-Fuzz history is offset by fuzzing our own DTO decoding (§12.4). |
| **In-house JSON parser** (as was done for TOML) | The TOML subset parses one small file mpvx writes itself. JSON here covers four external schemas (Drive, OAuth, `yt-dlp` info, mpv nodes), comes from untrusted sources, and has escape, Unicode and number edge cases. Owning that isn't worth it. |
| **nlohmann/json** | No reflection, so every field needs hand-written glue. Also slower and heavier per object. |
| **`http-header-fields=Authorization: …`** | Access tokens expire after about an hour, so the first seek or reconnect after that gets a 401. The token also appears in mpv logs and properties. Used only in the P0 spike. |
| **Loopback HTTP proxy** (`http://127.0.0.1:N/gd/<id>`) | Works, but it's another server to secure (any local process can reach it) and keep running. `stream_cb` gives the same control with no socket. |
| **libsecret** | Not installed by default here (§2.2), and adds a GLib dependency for about six D-Bus calls mpvx can make through the sd-bus it already links. |
| **Device-code flow** | Google allows only `drive.file` and `drive.appdata` with it, so an existing library can't be browsed. |
| **Recursive folder traversal** (`'<id>' in parents` per folder) | One API call per folder, so deep trees need thousands of round trips. Two flat queries per corpus build the same tree (§6.3). |
| **ffmpeg pipe into the upload** (no staging) | Nothing can resume it after a crash, because ffmpeg output isn't reproducible from a byte offset. Matroska written to a pipe also has no Cues, so the uploaded file seeks poorly. |
| **Google Picker** | It runs only inside a web page. An in-app Drive folder browser (§6.7) covers the need. |

---

## 3. Architecture

### 3.1 Components & Files

```
include/mpvx/cloud.hpp            Public types: AccountId, CloudUri, AccountState, TransferState, CloudService facade
src/cloud/
  endpoints.hpp                   CloudEndpoints {auth, token, revoke, api, upload} (overridable for tests)
  http.{hpp,cpp}                  libcurl RAII (easy/multi), CurlMultiLoop on T6, retry/backoff policy
  wire/drive.hpp                  glaze DTOs: File, FileList, ChangeList, About, Drive, UploadMeta
  wire/oauth.hpp                  ClientSecretFile ("installed"), TokenResponse, ErrorResponse
  wire/ytdlp.hpp                  InfoDict, Format, RequestedFormat, PlaylistEntry, SubprocessResult
  json.{hpp,cpp}                  kWireRead/kWireWrite opts; read<T>(string_view) -> Result<T>   (only TU set that includes glaze)
  oauth.{hpp,cpp}                 PKCE, loopback listener, authorization + token exchange, revoke
  token_provider.{hpp,cpp}        Per-account access-token cache, single-flight refresh
  secret_store.{hpp,cpp}          Secret Service over sd-bus; FileSecretStore fallback
  accounts.{hpp,cpp}              Clients + accounts registry, cloud-accounts.json, state machine (§4.5)
  drive_api.{hpp,cpp}             about.get, files.list/get/copy, drives.list, changes.*, resumable upload
  drive_stream.{hpp,cpp}          mpv stream_cb "gdrive" implementation (§5)
  drive_index.{hpp,cpp}           Per-account tree, on-disk cache, changes.list application (§6.3–6.4)
  drive_source.{hpp,cpp}          LibrarySource implementation for gdrive:// roots (§6.2)
  ytdlp.{hpp,cpp}                 Process spawning, -J resolution, progress parsing (§7.2–7.5)
  transfer_queue.{hpp,cpp}        Persistent queue, direct/staged executors, transfers.json (§7.10)
  links.{hpp,cpp}                 Drive share-link parsing, gdrive:// URI parse/format
src/library_source.hpp            LibrarySource interface + LocalSource (§6.2)
src/app/cloud_controller.{hpp,cpp}  Settings › Cloud bridge, wizard, transfers popover bridge
ui/components/settings/cloud-page.slint, ui/components/drive-browser.slint, ui/components/transfers-popover.slint
```

### 3.2 Thread Inventory (Additions to [Video Picker Spec §9.2](video-picker-ui-spec.md))

```mermaid
flowchart LR
    subgraph GUI["T0: Slint GUI Thread (no network, no D-Bus secrets, no spawn)"]
        UI["MainWindow, Settings › Cloud, Transfers popover"]
    end
    subgraph MPV["libmpv threads"]
        DMX["mpv demuxer thread (calls gdrive read/seek)"]
    end
    subgraph CLOUD["CloudService (std::jthread)"]
        T6["T6: Cloud I/O loop (curl_multi + sd-bus secrets)"]
        T7["T7a..c: Transfer executors (1–3)"]
        T8["T8: OAuth loopback listener (only while signing in)"]
        PF["Per-stream prefetcher (1 per open gdrive stream)"]
    end
    T3["T3: Library scanner"]
    UI -- "lock-free command push" --> T6
    UI -- "enqueue / pause / cancel" --> T7
    DMX -- "blocking read → window ring" --> PF
    PF -- "access_token() (may wait on refresh)" --> T6
    T3 -- "DriveSource::enumerate (index snapshot)" --> T6
    T6 -- "invoke_from_event_loop (coalesced)" --> UI
    T7 -- "progress (throttled 4 Hz)" --> UI
```

| Thread | Owner | Allowed | Forbidden |
| :--- | :--- | :--- | :--- |
| **T6: Cloud I/O** | `CloudService::io_thread_` | `curl_multi_*` for API calls (listing, changes, `about`, token refresh, thumbnail fetches), its **own** sd-bus connection for Secret Service calls, writing `cloud-accounts.json` and Drive index files | Slint model mutation, blocking on T0, holding a lock while posting to the event loop |
| **T7a–c: Transfer executors** | `TransferQueue::workers_` (`max_active_transfers`) | Spawning and reading `yt-dlp`, source GETs, chunked uploads, staging-dir file I/O, writing `transfers.json` (through a single writer, §7.10) | Touching `Player::handle()`, the GUI |
| **T8: OAuth listener** | `OAuthFlow` (short-lived `std::jthread`) | `poll()` on one loopback socket for at most 5 min, then exits | Anything else |
| **Per-stream prefetcher** | `DriveStream::prefetch_` | Range GETs on the stream's own easy handle, filling that stream's window ring | Calling mpv APIs |
| **mpv demuxer thread** | libmpv | Calls `read_fn` / `seek_fn` / `size_fn` / `cancel_fn`. May block, as `stream_cb.h` allows | — |

(As built, the library runs 2–4 thumbnail workers, `clamp(hw/2, 2, 4)`, and a short-lived dialog `jthread`; neither touches the network.)

**Invariants added to the existing six:**
1. **T0 never performs network I/O, Secret Service calls or `posix_spawn`.** Sign-in, account removal, saving and refresh are commands posted to T6 or T7.
2. **Each thread uses its own sd-bus connection,** because sd-bus objects aren't thread-safe. The file-dialog connection ([src/file_dialog.cpp](../src/file_dialog.cpp)) is not shared with T6.
3. **`TokenProvider::access_token()` never does I/O under its mutex.** It returns the cached token, or waits on a `std::shared_future` for a refresh that runs on T6 (§4.4). Never call it from T0.
4. **No thread waits for T0.**

### 3.3 URI Scheme

| URI | Meaning |
| :--- | :--- |
| `gdrive://<acct>/file/<fileId>` | A Drive file, played and read through `<acct>`'s token |
| `gdrive://<acct>/root` | Library root: the account's My Drive |
| `gdrive://<acct>/folder/<folderId>` | Library root: one folder and its subtree |
| `gdrive://<acct>/drive/<sharedDriveId>` | Library root: a shared drive |
| `gdrive://<acct>/shared-with-me` | Library root: videos shared with the account, shown flat |

- `<acct>` is the account's Drive `permissionId` (§4.2): stable, opaque, and not an email address.
- `CloudUri::parse` accepts only `[A-Za-z0-9_-]` in IDs and rejects anything else, so a URI can never inject into a request path.
- File IDs are unique across Drive, but whether a file can be read depends on the account, so the account is always part of a playback URI.
- The watch-history key drops the account: `gdrive:<fileId>` (§6.8).

---

## 4. Accounts & Authentication

### 4.1 BYO Client Setup (Settings › Cloud › Connect Google Drive)

If no OAuth client is registered, **Connect Google Drive** opens a numbered setup card. Each step has an **Open** button that launches the console page through `OpenURI`. Console URLs are checked again in P1, since Google reorganizes the console (the OAuth pages now sit under "Google Auth Platform").

| Step | Copy (UI) | Link |
| :- | :--- | :--- |
| 1 | **Create a Google Cloud project.** Any name works. It's yours and only you use it. | `console.cloud.google.com/projectcreate` |
| 2 | **Enable the Google Drive API** for that project. | `console.cloud.google.com/apis/library/drive.googleapis.com` |
| 3 | **Set up the consent screen.** Choose *External* and add your own Google account(s) under *Test users*. | `console.cloud.google.com/auth/overview` |
| 4 | **Publish the app** (*Audience › Publish app*). Otherwise Google signs mpvx out every 7 days. You'll see an "unverified app" notice when signing in; that's expected for a personal app. | `console.cloud.google.com/auth/audience` |
| 5 | **Create an OAuth client** of type **Desktop app**. | `console.cloud.google.com/auth/clients` |
| 6 | **Download the JSON** and import it here. | Button: **Import client_secret.json…** (portal file picker, [src/file_dialog.cpp](../src/file_dialog.cpp)) |

**Import validation:**
- The file must parse as `wire::ClientSecretFile`. The top-level key must be `installed`.
- If the key is `web`, show "This is a *Web application* client. Create a *Desktop app* client instead."
- `client_id` must end with `.apps.googleusercontent.com`, and `client_secret` must not be empty.
- Importing the same `client_id` again updates the stored secret instead of creating a duplicate.

**Advanced:** an expander labelled **Enter client ID manually** accepts two text fields, for users who don't want to keep the JSON file around.

### 4.2 Data Model

```cpp
// include/mpvx/cloud.hpp (domain types; wire DTOs live in src/cloud/wire/)
namespace mpvx::cloud {

struct ClientId  { std::string v; };   // short local slug, e.g. "c1"
struct AccountId { std::string v; };   // Drive permissionId

struct OAuthClient {
    ClientId id;
    std::string client_id;             // "<num>-<hash>.apps.googleusercontent.com"
    std::string label;                 // project_id from the JSON, editable
    // client_secret: Secret Service only (§4.6)
};

enum class AccountState : uint8_t { Connected, Refreshing, Offline, NeedsSignIn, Removing };

enum class ScopeSet : uint8_t {
    ReadAndAppFiles,                   // drive.readonly + drive.file   (default)
    Full,                              // drive                         (opt-in upgrade, §7.8)
};

struct Account {
    AccountId id;
    ClientId client;
    std::string email;                 // display only; may change
    std::string display_name;
    std::string photo_url;             // avatar, cached to $XDG_CACHE_HOME/mpvx/drive/<acct>.avatar
    ScopeSet scopes{ScopeSet::ReadAndAppFiles};
    bool can_read{false};              // drive.readonly (or drive) actually granted
    bool can_write{false};             // drive.file (or drive) actually granted
    AccountState state{AccountState::NeedsSignIn};
    std::string mpvx_folder_id;        // app-created "mpvx" folder (§7.8), lazily created
    int64_t added_at{0};
};

} // namespace mpvx::cloud
```

**Persistence:**
- **`$XDG_STATE_HOME/mpvx/cloud-accounts.json`** holds clients, accounts (without secrets), and the default save target `{account, folder_id, folder_name}`. It is written atomically by T6. All mpvx windows share it, so each takes over the changes of the others before it saves its own, under a lock on the folder.
- **Secret Service** holds each client's `client_secret` and each account's `refresh_token` (§4.6).
- **Memory only:** access tokens.

### 4.3 Sign-In Flow (per account)

Runs on T6 and T8. T0 only shows the "Waiting for your browser…" state, with a **Cancel** button.

1. **Listener.** Bind a TCP socket to `127.0.0.1:0`, getting an ephemeral port, IPv4 only. T8 `poll()`s it with a 5-minute timeout.
2. **PKCE.** Generate a `code_verifier` of 64 random bytes, base64url-encoded with no padding, from `getrandom(2)`. Set `code_challenge = BASE64URL(SHA-256(verifier))` and `code_challenge_method=S256`. `state` is 32 random bytes, base64url-encoded.
3. **Authorization URL.** `https://accounts.google.com/o/oauth2/v2/auth` with these parameters:
   - `client_id`
   - `redirect_uri=http://127.0.0.1:<port>`
   - `response_type=code`
   - `scope=https://www.googleapis.com/auth/drive.readonly https://www.googleapis.com/auth/drive.file`, or `…/auth/drive` for `Full`
   - `code_challenge`, `code_challenge_method=S256`, `state`
   - `access_type=offline`
   - `prompt=select_account consent`. **Both values are required.** `select_account` stops the browser from silently reusing whichever Google account is already signed in. `consent` makes sure Google issues a refresh token.
   - `login_hint=<email>`, only when reconnecting a known account.
4. **Open the browser** with portal `OpenURI`, falling back to `xdg-open` via `posix_spawn`.
5. **Callback.** T8 accepts **one** `GET /?code=…&state=…` (or `?error=…`). Any other method, path or `Host` header gets `400` and the listener keeps waiting. A `state` mismatch aborts the flow. T8 replies with a small static HTML page ("mpvx is connected. You can close this tab.") and closes the socket.
6. **Token exchange.** `POST https://oauth2.googleapis.com/token` with `grant_type=authorization_code`, `code`, `code_verifier`, `client_id`, `client_secret` and the same `redirect_uri`. Google requires the Desktop client's secret here even with PKCE; it is not treated as confidential.
7. **Granted scopes.** Read the space-separated `scope` field of the response. Google's granular consent lets users untick scopes. Set `can_read` and `can_write` from what was actually granted. If neither was granted, show "mpvx needs at least read access to your Drive" and revoke.
8. **Identity.** `GET /drive/v3/about?fields=user(permissionId,emailAddress,displayName,photoLink),storageQuota(limit,usage)`. If `permissionId` matches an existing account, it's a reconnect: replace the refresh token and keep the roots. Otherwise add a new account.
9. **Store and finish.** Save the refresh token (§4.6), write `cloud-accounts.json`, set `Connected`, and fetch the avatar.

The **Cancel** button and the timeout close the listener and discard the verifier. Only one sign-in can run at a time; while it runs, **Add account** is disabled.

### 4.4 Token Provider

One `TokenProvider` per account.

- **Cache.** The access token is kept in memory with an expiry computed on the **monotonic clock** (`now_steady + expires_in − 300 s`), so wall-clock changes and suspend don't matter.
- **`access_token()`:**
  - If the cached token is still valid, return it.
  - Otherwise join the in-flight refresh (`std::shared_future`) or start one on T6. **Single-flight:** many concurrent callers cause exactly one refresh.
- **Refresh.** `POST /token` with `grant_type=refresh_token`.
  - `invalid_grant` → `NeedsSignIn`. Reasons include a revoked token, the 7-day Testing-mode expiry, or a password change.
  - `invalid_client` → **every** account on that client goes to `NeedsSignIn`, with the message "Your OAuth client was deleted or its secret changed."
  - Network failures → `Offline`, retried with exponential backoff (1 s → 60 s, with jitter).
- **401 handling.** On a `401` from any API or media request, call `invalidate()` and retry the request **once** with a fresh token.

### 4.5 Account State Machine

| From | Event | To | UI |
| :--- | :--- | :--- | :--- |
| `NeedsSignIn` | Sign-in completes | `Connected` | Avatar, email, storage bar |
| `Connected` | Token near expiry | `Refreshing` → `Connected` | Nothing (invisible) |
| `Connected` / `Refreshing` | Network unreachable | `Offline` | Drive roots dimmed. Cached thumbnails and metadata stay visible. |
| `Offline` | Request succeeds | `Connected` | Roots restored, delta sync runs |
| Any | `invalid_grant` / `invalid_client` | `NeedsSignIn` | Banner on each of the account's roots: "Reconnect *email*" with a button. Transfers for the account pause with reason `needs_sign_in`. |
| Any | User clicks **Remove** | `Removing` → deleted | Confirmation dialog (below) |

**Removing an account:**
1. Confirm with `danger` styling: "Remove *email*? Its library folders and paused transfers are removed too. Nothing in your Drive is changed."
2. `POST https://oauth2.googleapis.com/revoke?token=<refresh_token>`, best effort.
3. Delete the account's secrets, Drive index, cached avatar and thumbnails, its `roots` entries, and its transfers.
4. Watch-history entries (`gdrive:<fileId>`) are kept, because another account may share the same files. **Clear watch history** removes them.

### 4.6 Secret Store (Secret Service over sd-bus)

```cpp
class SecretStore {
public:
    virtual ~SecretStore() = default;
    [[nodiscard]] virtual Result<std::string> get(std::string_view kind, std::string_view key) = 0;
    [[nodiscard]] virtual Result<void> put(std::string_view kind, std::string_view key, std::string_view secret,
                                           std::string_view label) = 0;
    [[nodiscard]] virtual Result<void> erase(std::string_view kind, std::string_view key) = 0;
};
// kind: "gdrive-refresh" (key = permissionId) | "gdrive-client-secret" (key = client_id)
```

- **`DbusSecretStore`** (runs on T6 with its own `sd_bus_open_user` connection):
  - `org.freedesktop.Secret.Service.OpenSession("plain", "")`.
  - Look up items with `SearchItems({application: "mpvx", kind, key})`.
  - Create them with `Collection.CreateItem(props, secret, replace=true)` on the `default` alias collection. Item label: `mpvx: Google Drive (<email>)`.
  - **Locked collection:** if `Unlock` returns a prompt path, call `Prompt.Prompt("")` and wait for its `Completed` signal, with a 2-minute timeout. Meanwhile the account shows "Unlock your keyring to continue".
  - **`plain` session:** the secret crosses the per-user session bus unencrypted. That's the same trust boundary as the keyring daemon itself. Negotiating `dh-ietf1024-sha256-aes128-cbc-pkcs7` is v2 (§15).
- **`FileSecretStore`** is the fallback when `org.freedesktop.secrets` has no owner:
  - File: `$XDG_STATE_HOME/mpvx/cloud-secrets.json`, created with `O_CREAT|O_EXCL`, mode `0600`, written atomically.
  - Settings › Cloud shows a warning row: "No system keyring found. Tokens are stored in a private file in your profile."
- **Migration:** if the Secret Service appears later, secrets move from the file to the keyring on the next start and the file is deleted.

### 4.7 Workspace Accounts

A Google Workspace admin can block unverified third-party apps. In that case sign-in fails with an `admin_policy_enforced` or `access_denied` error page. mpvx shows:

> "Your organization blocks apps it hasn't approved. Create an OAuth client in a Cloud project owned by your organization, then add this account with that client."

The account dialog's **Client** dropdown (§8.2) picks which OAuth client an account signs in with. This is why clients and accounts are separate lists (decision 2).

---

## 5. Streaming: the `gdrive://` Protocol

### 5.1 Registration

- **Where.** `mpv_stream_cb_add_ro(handle, "gdrive", &cloud_service, &drive_stream_open)` runs on **every** mpv handle mpvx creates, immediately after `mpv_initialize`: the player in [src/player.cpp](../src/player.cpp), and the thumbnail and probe handles in [src/library.cpp:1013](../src/library.cpp).
- **Without the cloud feature.** If the build has no cloud support (§9.1), or no account is connected, `open_fn` returns `MPV_ERROR_LOADING_FAILED`, and mpvx shows "Connect Google Drive to play this file".
- **Surfacing open errors.** mpv reports a failed open only as `MPV_EVENT_END_FILE` with `reason = MPV_END_FILE_REASON_ERROR`. `Player` forwards that to `PlayerCallbacks::on_error`, and the app maps a `gdrive://` failure to its message through `CloudService::last_stream_error(uri)`, which the stream records before returning the error code.
- **Injection.** `mpvx_core` never depends on the cloud library: `PlayerOptions::on_handle_created` and `LibraryService::set_mpv_handle_hook` take a `void(mpv_handle*)` that the app points at `cloud::register_gdrive`.

### 5.2 Open

`open_fn` runs on mpv's thread and may block. It has a hard 10-second timeout.

1. **Parse** `gdrive://<acct>/file/<id>` (§3.3). If the account is unknown or in `NeedsSignIn`, fail with a typed error that the UI maps to a reconnect prompt.
2. **Fetch metadata.** `GET /drive/v3/files/<id>?fields=id,name,size,mimeType,md5Checksum,headRevisionId&supportsAllDrives=true`.
3. **Fill `mpv_stream_cb_info`:** `cookie = new DriveStream{…}`, plus `read_fn`, `seek_fn`, `size_fn` (returns `size`), `close_fn` and `cancel_fn`.
4. **Start the prefetcher** on the first window at offset 0 (§5.3).
5. **Per-file mpv options,** applied by `Player::load_file` for `gdrive://` URIs:
   - `force-media-title=<name>`, so the title bar never shows a URI.
   - `cache=yes`. I believe `cache=auto` keys off mpv's "network stream" flag, which a `stream_cb` stream doesn't set; `P0-V3` confirms this.

### 5.3 Read Path: Windowed Range Fetching

```
[ consumed | window k (being read) | window k+1 (prefetched) | window k+2 (in flight) ]
```

- **Request.** `GET https://www.googleapis.com/drive/v3/files/<id>?alt=media&supportsAllDrives=true` with headers `Authorization: Bearer …` and `Range: bytes=a-b`. One HTTP/2 connection per account is multiplexed (`CURLPIPE_MULTIPLEX`).
- **Slow start.** The first window after open or seek is **1 MiB**, to minimize time to first frame. Each later window doubles, up to **16 MiB**. At most **2 windows ahead** are kept, so this layer holds at most 48 MiB. mpv's demuxer cache sits on top.
- **Parallelism.** If the reader catches up with the in-flight window twice in a row (starvation), the prefetcher starts the following window on a second request at the same time. At most **2 concurrent** requests per stream, which covers high-bitrate remuxes on paths where one TCP stream limits throughput.
- **`read_fn`:**
  - Copies from the current window, blocking on a condition variable until bytes arrive.
  - Returns `0` at `size` (EOF).
  - Returns `-1` after the retry budget is exhausted (§5.6) or when cancelled.
- **Integrity.** Each `206` response's `Content-Range` total must equal the `size` recorded at open.
  - A mismatch means the file was replaced mid-play: fail with "This file changed on Drive. Reopen it to play the new version."
  - A `200` (not `206`) for an offset > 0 is treated as an error, never silently read from byte 0.

### 5.4 Seek

`seek_fn(offset)`:
- If `offset` is inside a buffered or in-flight window, move the read cursor and return `offset`.
- Otherwise abort in-flight requests (`curl_multi_remove_handle` plus the abort flag), drop the windows, restart slow start at `offset`, and return `offset`.
- Offsets outside `[0, size]` return `MPV_ERROR_GENERIC`.

### 5.5 Cancel & Close

- **`cancel_fn`** sets `std::atomic<bool> cancelled`. The curl `XFERINFOFUNCTION` returns non-zero, so the transfer aborts, and blocked readers wake up and return `-1`.
- **`close_fn`** joins the prefetcher (`request_stop()` + `join`) and frees the cookie.

### 5.6 Error & Retry Policy (Streams and API Calls)

| Response | Meaning | Action |
| :--- | :--- | :--- |
| `401` | Access token expired or revoked | `invalidate()` + retry once (§4.4). A second 401 means `NeedsSignIn`. |
| `403 userRateLimitExceeded` / `rateLimitExceeded` / `429` | Quota pressure | Exponential backoff with full jitter, 0.5 s → 16 s, up to 6 tries |
| `403 downloadQuotaExceeded` | File downloaded too often (common on popular shared files) | Fail: "Google has temporarily limited downloads of this file. Try again later." |
| `403 cannotDownloadAbusiveFile` | Google flagged the file | Ask: "Google flagged this file as potentially harmful. Play anyway?" On confirmation, retry with `acknowledgeAbuse=true` (remembered for this session only). |
| `404` | Deleted, or no longer shared with this account | Fail: "This file is no longer available to *email*." |
| `5xx`, timeout, connection reset | Transient | Retry with backoff. A stream keeps retrying for up to **30 s** while mpv's cache drains, then fails. |
| `416` | Range past the end | Treat as EOF |

### 5.7 Opening Drive Links

**Open › Open Drive Link…** (or pasting into the existing URL entry) accepts:
- `https://drive.google.com/file/d/<id>/…`
- `https://drive.google.com/open?id=<id>`
- `https://drive.google.com/uc?id=<id>&…`
- `https://drive.google.com/drive/folders/<id>` — offers **Add as library folder** (§6.7) instead of playing

`links::parse_drive_link` extracts and validates the ID (§3.3 charset). To pick an account, mpvx tries `files.get` with each `Connected` account, in last-used order, and plays with the first that succeeds. If none can read the file: "None of your connected accounts can open this file."

### 5.8 Sidecar Subtitles

When a `gdrive://` file loads and `SubtitlesConfig::sub_auto` isn't off:
- **Find siblings.** Look in the Drive index (§6.3) for files in the same parent whose names start with the video's base name and end in `.srt`, `.ass`, `.ssa`, `.vtt` or `.sub`.
- **Without an index** (the video came from a pasted link): a single `files.list` with `q='<parent>' in parents and trashed=false`.
- **Load** each match with `sub-add gdrive://<acct>/file/<subId> auto`. Language selection then follows the existing preferred-languages setting.

---

## 6. Library Integration

### 6.1 Prerequisite: Multiple Roots (Local Only, Ships First)

Today `LibraryConfig` has a single `root`. Before any Drive code lands, it becomes:

```cpp
struct LibraryConfig {
    [[=cfg::label("Library folders"),
      =cfg::help("Folders the library scans. Local folders and Google Drive folders can be mixed. "
                 "Empty uses the system Videos folder."),
      =cfg::roots{}]]
    std::vector<std::string> roots;   // URIs: absolute local paths or gdrive://… (§3.3); max 32
    // thumbnails, clear_thumbnail_cache, clear_watch_history: unchanged
};
```

- **File format.** A TOML string array: `roots = ["/home/u/Videos", "gdrive://0123…/folder/1AbC…"]`. The TOML subset already parses string arrays (limit 64, `src/toml_subset.hpp:52`), so the parser doesn't change.
- **Migration.** On load, if the legacy key `library.root` is present and `roots` is absent, then `roots = [root]`. The writer emits only `roots`. The problem list reports "moved `library.root` to `library.roots`" as **Info**, not a warning, so it never triggers the startup problems toast or a `config.toml.bak`. `cfg::was` can't express this (the type changes, and the rule depends on `roots` being absent), so the custom config codec (`ConfigCodec`, which also owns `[keybinds]`) claims the legacy key and applies it after parsing.
- **Normalization.** Entries are trimmed and lexically normalized (no trailing slash) silently. Entries that are neither an absolute path nor a `gdrive://` library-root URI, duplicates, nested roots and entries past 32 are dropped one by one with a Warning; one bad entry never discards the others.
- **Home with several roots.** With one root, Home, the sidebar and breadcrumbs behave exactly as before. With several, the sidebar's depth-1 nodes are the roots themselves (subfolders at depth 2), Home shows one shelf per root plus the merged Continue Watching, and breadcrumb 0 is "Library". Going up from a root returns Home.
- **Settings row.** A new `SettingKind::RootList` row lists each root with its icon (folder or cloud plus avatar), display name, and a remove button. Two buttons follow: **Add folder…** (portal picker) and **Add Google Drive folder…** (§6.7, shown only when an account is connected).
- **Duplicates.** A root nested inside another root of the same kind and account is rejected: "Already included in *Parent*".

### 6.2 `LibrarySource` Interface

This is the shape, not final signatures. The two-stage scanner ([Video Picker Spec §10.2](video-picker-ui-spec.md)) calls sources instead of `std::filesystem` directly.

```cpp
// src/library_source.hpp
struct MediaHint {                        // what a source knows without probing bytes
    double duration_sec{0.0};
    uint32_t width{0}, height{0};
};

struct SourceEntry {
    std::string_view id;                  // local: canonical path · drive: fileId
    std::string_view name;
    std::string_view parent_id;
    bool is_dir{false};
    uint64_t size{0};
    int64_t mtime_ns{0};
    std::string_view content_tag;         // drive: md5Checksum, else modifiedTime · local: empty
    std::optional<MediaHint> hint;
    std::string_view thumbnail_url;       // drive: thumbnailLink · local: empty
};

class RangeReader {                       // pread-like; used by cover probes (§6.6)
public:
    virtual ~RangeReader() = default;
    [[nodiscard]] virtual Result<size_t> read_at(uint64_t offset, std::span<std::byte> out) = 0;
    [[nodiscard]] virtual uint64_t size() const noexcept = 0;
};

class LibrarySource {
public:
    virtual ~LibrarySource() = default;
    [[nodiscard]] virtual std::string_view root_uri() const noexcept = 0;
    [[nodiscard]] virtual std::string display_name() const = 0;          // "Videos", "My Drive", "Anime (Shared drive)"
    [[nodiscard]] virtual SourceAvailability availability() const noexcept = 0;  // Ready | Offline | NeedsSignIn
    // Walks the subtree; entries are valid only during the callback (arena-interned by the caller).
    [[nodiscard]] virtual Result<void> enumerate(std::stop_token, std::function_ref<void(const SourceEntry&)>) = 0;
    [[nodiscard]] virtual std::string playback_uri(const SourceEntry&) const = 0;
    [[nodiscard]] virtual std::string history_key(const SourceEntry&) const = 0;
    [[nodiscard]] virtual std::unique_ptr<RangeReader> open_range(const SourceEntry&) = 0;
};
```

- **`LocalSource`** wraps today's filesystem code without behaviour changes. Its `history_key` returns the canonical path, as today.
- **`DriveSource`** reads from the in-memory Drive index (§6.3). `enumerate` makes no network calls; it walks a snapshot. Its `open_range` uses the same window fetcher as §5.3, with a fixed 256 KiB window.

### 6.3 Drive Index (Per Account)

**Corpora.** Only those needed by that account's roots:
- **`user`** (My Drive and shared-with-me items), if any root is `root`, `folder/…` or `shared-with-me`
- **`drive` + `driveId`**, once per `drive/<id>` root

**Full scan.** Per corpus, two paginated `files.list` calls with `pageSize=1000`, plus `supportsAllDrives=true` and `includeItemsFromAllDrives=true`:

| Query | `q` | `fields` |
| :--- | :--- | :--- |
| Folders | `mimeType = 'application/vnd.google-apps.folder' and trashed = false` | `nextPageToken,incompleteSearch,files(id,name,parents,driveId)` |
| Candidates | `(mimeType contains 'video/' or mimeType = 'application/octet-stream' or mimeType = 'application/vnd.google-apps.shortcut' or mimeType contains 'text/' or mimeType = 'application/x-subrip') and trashed = false` | `nextPageToken,incompleteSearch,files(id,name,mimeType,size,md5Checksum,modifiedTime,parents,thumbnailLink,videoMediaMetadata(width,height,durationMillis),shortcutDetails(targetId,targetMimeType))` |

**Filtering and resolution:**
- Drive sometimes labels `.mkv` and other containers `application/octet-stream`, so candidates go through the existing branchless extension classifier ([Video Picker Spec §8.2](video-picker-ui-spec.md)) to separate videos, subtitles (kept for §5.8) and junk.
- Shortcuts whose `targetMimeType` is a video or folder are resolved through `targetId`. Shortcut cycles are cut at depth 8.
- `incompleteSearch=true` is logged and shown as "Some items may be missing; refresh later" on that root. It is rare outside `allDrives`, which mpvx never uses.

**Tree.** `DriveTree` maps `fileId → {name, parents[], kind}` and keeps a child index. Each root's subtree is computed locally. A file with several parents (legacy multi-parent files) appears under each one.

**Publishing.** Pages are published to the scanner progressively, so a 100 000-item Drive shows its first shelves after the first page, not after the full listing. A sync publishes only when it changed the index: a delta with no changes (focus, the refresh after a save) never makes the library rescan, so the picker isn't rebuilt for nothing.

**On-disk cache.**
- File: `$XDG_CACHE_HOME/mpvx/drive/<acct>.index.json`, written by glaze on T6 (atomic rename). It holds `{version, start_page_tokens, folders[], files[]}`.
- Any parse or version error triggers a full rescan; it's only a cache.
- Startup loads it immediately (no network), then runs a delta sync (§6.4).

### 6.4 Delta Sync

- **Get the token first.** `changes.getStartPageToken` (per corpus) is requested **before** the full scan's first `files.list`. Changes made during the scan are then replayed instead of lost.
- **Fetch.** `changes.list?pageToken=…&pageSize=1000&includeItemsFromAllDrives=true&supportsAllDrives=true&fields=nextPageToken,newStartPageToken,changes(fileId,removed,file(<candidate fields>,trashed))`.
- **Apply:**
  - `removed` or `trashed` → erase
  - folder → upsert and re-parent its subtree
  - candidate → upsert
  - anything else → ignore
- **Save.** Persist `newStartPageToken` together with the index, so the two are always written together.
- **When it runs:**
  - on startup
  - when the window regains focus (at most once a minute)
  - every 5 minutes while the library view is visible
  - every minute for accounts that are Offline, until they reconnect
  - on manual **Refresh**
  - after a Save to Drive transfer completes. The change feed can lag an upload by minutes, so the saved file is first fetched with `files.get(<candidate fields>)` and upserted directly, then the delta sync runs.
- **One token per account or per shared drive?** I believe a user-level token with `includeItemsFromAllDrives` also reports shared-drive changes; `P0-V4` checks this. If it doesn't, each `drive/<id>` root keeps its own token and passes `driveId`.

### 6.5 Snapshot Mapping

| `ScannedVideoItem` field | Drive source |
| :--- | :--- |
| `path` | `gdrive://<acct>/file/<id>` |
| `cache_key` | `compute_media_cache_key("gdrive:" + id, …)`. The `mtime_ns` and `size` arguments come from `modifiedTime` and `size`, and `md5Checksum` is mixed in when present. |
| `title`, `episode_line`, `episode_code`, `raw_name` | `name` through the existing filename parser ([src/media_meta.cpp](../src/media_meta.cpp)) |
| `duration_sec`, `duration_text` | `videoMediaMetadata.durationMillis / 1000` (when present; otherwise filled by the probe tier) |
| `res_label` | `videoMediaMetadata.width/height`, otherwise a filename hint |
| `codec_label` | Filename hint only. Drive doesn't report codecs; a later probe may fill it. |
| `mtime_ns`, `file_size` | `modifiedTime`, `size` |
| `ambient_rgba`, bleed | Computed from the thumbnail, as for local files |

### 6.6 Thumbnails (Drive Tiers, before the [Video Picker §7.5](video-picker-ui-spec.md) Pipeline)

1. **Tier 0, Drive thumbnail.** `GET <thumbnailLink>` with the size suffix replaced by `=s320` and the Bearer header. Decode it, letterbox to `320×180`, and write `.mpxt` immediately: thumbnail links expire after a few hours, so they are never stored. Runs on T6, at most 4 in flight per account.
2. **Tier 1, embedded or sidecar cover.**
   - The existing EBML/ISOBMFF cover probe runs over `DriveSource::open_range` (§6.2), typically 2–3 small range reads.
   - Sidecar `cover.jpg`/`poster.jpg` files are found in the Drive index and fetched with `alt=media`.
3. **Tier 2, frame at 10%.**
   - An offscreen mpv handle opens the `gdrive://` URI. This costs real bandwidth (it seeks into the file).
   - It runs only for cards currently in the viewport, with at most **1** concurrent Drive extraction, and only when **Thumbnails** is on.
   - Never on metered networks (`NetworkManager` `Metered` property via sd-bus when available; otherwise this tier is allowed).

**No thumbnail.** Recently uploaded videos often have no `thumbnailLink` until Google finishes processing them. An item without one is retried at the next delta sync that touches it, or when its card becomes visible and its last attempt is more than 24 hours old.

### 6.7 UI: Sidebar, Roots & Drive Folder Browser

**Sidebar.**
- Drive roots appear among local roots in `roots` order.
- Each shows a Lucide `cloud` glyph with the account's avatar as a 14 px badge at the lower right.
- The display name is the folder name, "My Drive", the shared drive's name, or "Shared with me".
- Hovering shows the email address.

**Folder tree.**
- Drive folders expand lazily from the in-memory tree, so expanding costs no API call.
- `has_children` is exact because the whole folder set is indexed.

**Availability.**
- **`Offline`:** root rows and cards render at 55% opacity. Cards stay clickable if a cached thumbnail exists; clicking explains "You're offline."
- **`NeedsSignIn`:** a glass banner in the root's shelf header reads "*email* needs to sign in again" with a **Reconnect** button (§4.3 with `login_hint`).

**Continue Watching and Recent.** These mix local and Drive items. Drive items play through their account (§6.8).

**Drive folder browser** (`ui/components/drive-browser.slint`). A modal that serves **Add Google Drive folder…** and **Save to › Choose folder…**:
- **Header:** an account dropdown with avatars, and **Add account…** as the last entry.
- **Left list:** My Drive, Shared drives (from `drives.list`), Shared with me.
- **Main list:** the folders under the current folder, with breadcrumbs. Listing goes through `files.list` on T6, or the index when the account already has one.
- **Footer:**
  - **Select "*folder*"** (primary)
  - **New folder** (only in save mode; it creates an mpvx-owned folder, §7.8)
  - **Cancel**
- **Keyboard:** `Enter` opens the folder, `Backspace` goes up, `Esc` cancels, matching the Settings conventions.

### 6.8 Watch History

- **Key.** `gdrive:<fileId>`, stored in the existing `watch-history.tsv` (path keys at [src/library.cpp:2645](../src/library.cpp)).
- **Playing from Continue Watching.** Resolve `fileId` to its accounts through the Drive indexes. Use the account of the root the item appears under; otherwise the most recently used `Connected` account that can read it.
- **Files no longer in any index** (deleted or unshared) still show in Continue Watching with their cached thumbnail. Clicking one shows "No longer available", with **Remove from history**.

---

## 7. Save to Drive (yt-dlp)

### 7.1 Entry Points

| Entry point | Shown when | Action |
| :--- | :--- | :--- |
| Player menu › **Save to Drive** | The current media is an `http(s)` URL (played directly or through mpv's ytdl hook), and at least one account has `can_write` | Queue the current media with mpv's format choice (§7.3) |
| App menu › **Save URL to Drive…** | Some account has `can_write` | A dialog with a URL field, a target (account plus folder, defaulting to the last used), and a format preset. A Drive link here becomes `files.copy` (§7.11). |
| A card's context menu on a Drive item | — | Not a save action. **Open in Drive** (`webViewLink` via `OpenURI`) |

The save dialog and the player action both show the target as "*folder* · *email*", with **Change…** opening the Drive folder browser (§6.7) in save mode.

### 7.2 Resolution

1. **Currently playing through the ytdl hook.** On `file-loaded`, T1 reads `user-data/mpv/ytdl/json-subprocess-result` with `mpv_get_property_async` (`MPV_FORMAT_NODE`). Its `stdout` member holds yt-dlp's JSON, which is parsed into `wire::ytdlp::InfoDict` on T7. That way the saved format is exactly what was playing.
2. **Otherwise** spawn `yt-dlp` (§7.6) with `-J --no-playlist --no-warnings -f <format> -- <url>`. A playlist URL instead gets `-J --flat-playlist -- <url>`, and each entry becomes its own transfer (§7.9).

**Refusals** (shown with a clear reason, never queued):
- `is_live == true` or `live_status in {is_live, is_upcoming}`: "Live streams can't be saved."
- Any requested format with `has_drm == true`: "This video is DRM-protected."

**Expiring URLs.** Media URLs from extractors expire (often after a few hours). A transfer stores the **page URL** and the **`format_id`s**, never the media URLs. It resolves again (`-f <format_id(s)>`) right before starting, on resume, and on a source `403`/`410`.

### 7.3 Format Selection

1. **From mpv:** if the item came from the player, use mpv's `ytdl-format` option value, read asynchronously.
2. **Otherwise** use `CloudConfig::save_format` (§8.1). Empty means `bv*+ba/b`, the same default mpv uses.
3. **Without ffmpeg:** if `ffmpeg` isn't on `PATH`, rewrite the expression to single-file formats (`b`), and the dialog notes "Install ffmpeg to save the highest quality."

### 7.4 Choosing a Path

`plan_transfer(const InfoDict&) -> TransferPlan`:

| Condition | Path |
| :--- | :--- |
| No `requested_formats` (single format), and `protocol ∈ {https, http}`, and no `fragments` | **Direct** (§7.5.1) |
| Anything else: separate video + audio, `m3u8*`, `http_dash_segments`, fragmented | **Staged** (§7.5.2) |

### 7.5 Executors

#### 7.5.1 Direct (no disk)

```
source GET (curl, yt-dlp http_headers, Range when resuming)
   → bounded ring buffer (32 MiB)
   → resumable upload, 8 MiB chunks (multiples of 256 KiB)
```

- **Headers.** Source requests use the format's `http_headers` from the info dict (User-Agent, Referer, Cookie). Headers are passed with `CURLOPT_HTTPHEADER`, never on a command line.
- **Total size.** `filesize` if known, then `Content-Length`, otherwise unknown (`Content-Range: bytes a-b/*` until the final chunk).
- **Resume:**
  - If the source sent `Accept-Ranges: bytes`, resume with `Range: bytes=<uploaded>-` from Drive's confirmed offset (§7.7).
  - Otherwise the transfer restarts from 0 with a new upload session, and the UI shows that (progress resets).

#### 7.5.2 Staged

1. **Free space.** `statvfs(staging_dir)` must cover `Σ(filesize or filesize_approx) × 1.1 + 256 MiB`. Otherwise fail: "Not enough space in *dir* to prepare this video" with a **Change folder…** link. If the size is unknown, mpvx starts anyway and watches free space every 5 s, pausing at 512 MiB.
2. **Drive storage.** Use `storageQuota.limit − usage` from `about.get`. If the known size exceeds it, fail early with "Not enough space in *email*'s Drive."
3. **Download** into `staging_dir/<transfer-id>/`. The directory name is the opaque ID, never the title:
   ```
   yt-dlp --newline --progress --no-warnings --no-playlist -c
          -f <format_id(s)> --embed-thumbnail --write-thumbnail --convert-thumbnails jpg
          --merge-output-format mkv
          -P <staging>/<id> -o "media.%(ext)s"
          --progress-template "download:mpvx\t%(progress.status)s\t%(progress.downloaded_bytes)s\t%(progress.total_bytes)s\t%(progress.total_bytes_estimate)s\t%(progress.speed)s\t%(progress.eta)s"
          --print-to-file after_move:filepath <staging>/<id>/result.txt
          [--embed-subs --sub-langs <subtitle languages> --convert-subs srt]
          [--cookies-from-browser <browser>]
          -- <page-url>
   ```
   - `mkv` holds any codec mix without re-encoding. If both streams are MP4-compatible and the user picks the MP4 preset, `mp4` is used instead.
   - The thumbnail is embedded as cover art (players and the library's cover probe, §6.6, read it) and kept as `media.jpg` for the upload's Drive thumbnail (§7.8). JPEG because MP4 can't hold a WebP cover.
   - Progress lines are parsed by a total, allocation-free tab splitter (fuzzed, §12.4). Non-matching lines go to the transfer's diagnostic tail (last 40 lines).
4. **Upload** the file named in `result.txt` with a known size (§7.7). Subtitles are already embedded in it (§7.8).
   Each transfer records the staging folder it started in, so changing `staging_dir` applies to new downloads only.
5. **Clean up.** Delete `staging_dir/<id>/` only after state reaches `Done`, or after the user cancels.

**Resume.** `yt-dlp -c` continues partial downloads in the same directory. The upload resumes from Drive's confirmed offset.

### 7.6 Spawning yt-dlp

- **Process.** `posix_spawn` with an explicit `argv` and no shell. The URL always follows `--`, so a URL starting with `-` can't be read as an option. stdout and stderr use pipes, and stdin is `/dev/null`.
- **Environment.** Inherited, minus `PYTHON*` variables.
- **Process group.** The child gets its own (`POSIX_SPAWN_SETPGROUP`), so **Cancel** can `kill(-pgid, SIGTERM)`, then `SIGKILL` after 5 s, also stopping the ffmpeg child.
- **Binary.**
  - `CloudConfig::ytdlp_path`, otherwise `yt-dlp` on `PATH`.
  - `yt-dlp --version` runs once per session and is shown in Settings.
  - On extractor failure (non-zero exit with `ERROR:` in the stderr tail), the transfer fails with that line and the hint "Updating yt-dlp often fixes this."
- **Login-only content.** The `--cookies-from-browser` setting (§8.1). When yt-dlp reports a sign-in requirement, the failure suggests that setting.

### 7.7 Resumable Upload Protocol

- **Start a session.** `POST https://www.googleapis.com/upload/drive/v3/files?uploadType=resumable&supportsAllDrives=true&fields=id,webViewLink,size`:
  - Headers: `X-Upload-Content-Type: <mime>`, and `X-Upload-Content-Length: <n>` if known.
  - Body: the JSON metadata (§7.8).
  - The response's `Location` header is the **session URI**. It's persisted before any bytes are sent.
- **Chunks.** `PUT <session>` with `Content-Range: bytes a-b/<total or *>`. Every chunk except the last is a multiple of 262 144 bytes (default 8 MiB = 32 × 256 KiB).
  - `308 Resume Incomplete` with `Range: bytes=0-n` confirms `n+1` bytes. Continue from `n+1`, **not** from what was sent.
  - `200`/`201` returns the created file's JSON, and the transfer moves to `Done`.
- **Status query** (on resume, or after any error): `PUT <session>` with an empty body and `Content-Range: bytes */<total or *>`.
- **Errors:**
  - `404`/`410` on the session (expired, roughly a week) → start a new session from offset 0.
  - `5xx` → backoff as in §5.6, then a status query.
  - `401` → refresh and retry. The session URI itself doesn't require the token, but Google accepts it.

### 7.8 Drive Metadata, Target Folder & Dedupe

```json
{
  "name": "<sanitized title>.<ext>",
  "mimeType": "video/x-matroska",
  "parents": ["<folder id>"],
  "description": "<webpage_url>",
  "appProperties": { "mpvx_src": "<extractor_key>:<id>", "mpvx_ver": "1" },
  "contentHints": { "thumbnail": { "image": "<base64url JPEG ≤ 2 MB>", "mimeType": "image/jpeg" } }
}
```

- **Name.** Control characters are stripped, and the name is truncated at 200 UTF-8 bytes on a code-point boundary. Drive allows `/` and duplicate names, so no other escaping is needed.
- **Thumbnail.** For staged saves, the `media.jpg` yt-dlp wrote; otherwise yt-dlp's `thumbnail` URL, fetched (JPEG only). Sent so the Drive card looks right before Google's processing finishes, and for files Google can't generate a thumbnail for (e.g. AV1 in MKV). Google may replace it with its own generated thumbnail.
- **Target folder and scopes:**
  - With `ReadAndAppFiles`, the default target is an **mpvx-created folder named `mpvx`** in My Drive, created on first save and remembered in `Account::mpvx_folder_id`. `drive.file` can always write to folders mpvx created.
  - **New folder** in the browser creates mpvx-owned subfolders.
  - Picking a folder mpvx **didn't** create: if `P0-V6` shows `drive.file` can't add children to a user folder, the browser marks such folders "Needs full Drive access". Selecting one offers **Allow saving anywhere**, which signs in again with `ScopeSet::Full` (§4.3). If `P0-V6` shows it can, this upgrade path is removed.
- **Dedupe.** Before starting, query `appProperties has { key='mpvx_src' and value='<extractor_key>:<id>' } and trashed=false`. If there's a match, the dialog shows "Already in *folder* (saved *date*)" with **Open**, **Save another copy** and **Cancel**.

**Subtitles.** yt-dlp embeds them as subtitle tracks (`--embed-subs`, converted to SRT; MP4 gets `mov_text`), so the saved video carries them and no separate `.srt` files land in the folder. Without `--write-subs`, yt-dlp deletes the subtitle files after embedding. Sidecar discovery (§5.8) still handles `.srt` files that users put next to videos themselves.

### 7.9 Playlists

- `--flat-playlist -J` lists entries without resolving their media.
- The dialog shows the count and a checkbox list, all selected by default (virtualized for 1 000+ entries).
- Each selected entry becomes its own transfer in playlist order, with the playlist title as an optional subfolder (**Save into a folder named "*playlist*"**, on by default).
- Entries are resolved one at a time, right before each starts (§7.2).

### 7.10 Transfer Queue

```cpp
enum class TransferState : uint8_t {
    Queued, Resolving, Downloading /*staged only*/, Uploading, Paused, Failed, Done, Cancelled };

struct TransferRecord {                       // persisted (wire DTO in transfers.json)
    std::string id;                           // 128-bit random, hex
    std::string account;                      // permissionId
    std::string folder_id;
    std::string page_url;                     // or drive file id for files.copy
    std::vector<std::string> format_ids;
    std::string kind;                         // "direct" | "staged" | "copy"
    std::string title;
    std::string state;                        // TransferState spelling
    std::string session_uri;                  // empty until created
    uint64_t total_bytes{0};                  // 0 = unknown
    uint64_t confirmed_bytes{0};              // Drive-confirmed upload offset
    std::string error_code, error_message;    // when Failed / Paused with reason
    std::string drive_file_id;                // when Done
    int64_t created_at{0}, updated_at{0};
};
```

- **File.** `$XDG_STATE_HOME/mpvx/transfers.json`. One writer actor on T6 takes updates from the T7 executors and flushes atomically on state changes, and at most every 2 s for progress.
- **Concurrency.** `max_active_transfers` (1–3, default 1) executors. Resolution (`yt-dlp -J`) counts toward the same limit.
- **Startup.**
  - Records in `Resolving`, `Downloading` or `Uploading` become `Paused` (`interrupted`).
  - If `resume_transfers_on_start` is set, they're re-queued once the account is `Connected`.
- **Retries.** Transient failures are retried 5 times with backoff (10 s → 10 min). After that the transfer is `Failed` with a **Retry** button.
- **History.** `Done` records are session-only: the popover lists them until mpvx quits, but they're never written to `transfers.json` (and are dropped if an older file has them). `Cancelled` records are kept for 7 days, then pruned. `Failed` records stay until removed or retried.
- **Two instances.** `flock(LOCK_EX|LOCK_NB)` on `transfers.json.lock`. A second mpvx instance shows transfers read-only, with the note "Transfers are managed by another mpvx window."

### 7.11 Drive Links → `files.copy`

- **Request.** For a Drive file link, Save calls `POST /drive/v3/files/<id>/copy?supportsAllDrives=true&fields=id,webViewLink` with `{name, parents, appProperties}`.
- **Why it's instant.** The copy happens on Google's side, so no bytes pass through the client.
- **Fallback.** If the source account can't read it but another connected account can, mpvx uses that account to copy the file into its own Drive. Cross-account copies go through the *target* account, so that account must be able to read the source.

### 7.12 Transfers UI (`ui/components/transfers-popover.slint`)

**Header indicator.** A glass pill in the window header, visible only while transfers exist. It shows a progress ring for the aggregate, and a count badge.

**Popover rows:**
- Thumbnail, title, target ("*folder* · *email*")
- State line, for example "Downloading 412 MB of 1.2 GB · 18 MB/s · 0:43 left"
- Thin progress bar. **Staged** transfers show two segments: *Prepare*, then *Upload*.
- **Row actions:**
  - Active: Pause, Cancel
  - `Paused`: Resume, Cancel
  - `Failed`: Retry, Details (diagnostic tail, copyable), Remove
  - `Done`: **Play** (`gdrive://` URI), **Open in Drive**

**Notifications.** Completion and failure post a desktop notification via the portal `Notification` interface, only when the window isn't focused.

---

## 8. Settings

### 8.1 `CloudConfig` (`config.toml` `[cloud]`)

```cpp
struct CloudConfig {
    [[=cfg::label("Google Drive"), =cfg::help("Show Drive folders, play Drive videos and save to Drive.")]]
    bool enabled = true;

    [[=cfg::label("Save format"), =cfg::help("yt-dlp format for saving. Empty follows what mpv plays (bv*+ba/b)."),
      =cfg::placeholder("bv*+ba/b"), =cfg::group("Saving")]]
    std::string save_format;

    [[=cfg::label("Container"), =cfg::help("Used when video and audio are merged.")]]
    SaveContainer save_container = SaveContainer::Mkv;          // Mkv | Mp4

    [[=cfg::label("Save subtitles"), =cfg::help("Embed subtitles in your preferred languages in the saved video.")]]
    bool save_subtitles = true;

    [[=cfg::label("Simultaneous transfers"), =cfg::range{1, 3, 1}]]
    double max_active_transfers = 1;

    [[=cfg::label("Resume transfers at startup")]]
    bool resume_transfers_on_start = true;

    [[=cfg::label("Staging folder"), =cfg::help("Where videos are prepared before upload. Empty uses the cache folder.")]]
    std::filesystem::path staging_dir;                           // empty = $XDG_CACHE_HOME/mpvx/staging

    [[=cfg::label("yt-dlp"), =cfg::help("Path to yt-dlp. Empty searches PATH."), =cfg::text{.placeholder = "yt-dlp"}]]
    std::string ytdlp_path;

    [[=cfg::label("Browser cookies"), =cfg::help("Let yt-dlp use a browser's sign-ins for videos that require them.")]]
    CookieBrowser cookies_from_browser = CookieBrowser::None;   // None | Firefox | Chromium | Chrome | Brave | …

    [[=cfg::label("Drive thumbnails from video frames"),
      =cfg::help("When Drive has no preview image, grab a frame. Uses some bandwidth.")]]
    bool frame_thumbnails = true;

    friend bool operator==(const CloudConfig&, const CloudConfig&) = default;
};
```

- `Config` gains `CloudConfig cloud;`, and `Category` gains `Cloud`, between `Library` and `MiniPlayer`.
- **New `SettingKind`s:**
  - `Text`: single-line input, committed on `Enter` or blur, then validated.
  - `RootList` (§6.1).
- **Validation:**
  - `save_format` may be empty (follow mpv, `bv*+ba/b`) and must not contain control characters. yt-dlp itself validates the expression at resolve time.
  - `ytdlp_path` must be empty or an executable absolute path, checked by a per-field `cfg::validate{&fn}` annotation (every Text field also rejects control characters).
- **Annotations.** `cfg::text` is the existing base of `label`/`help`, so the new ones are `cfg::placeholder("…")` (hint in an empty Text input), `cfg::group("…")` (sub-heading on the page, used for §8.2's Saving / yt-dlp / Library groups) and `cfg::validate{&fn}`.

### 8.2 Settings › Cloud Page Layout

1. **Accounts** (custom section, like Keybinds):
   - One row per account: avatar, name, email, state chip, storage bar (`usage/limit`), and a **⋯** menu (Reconnect, Allow saving anywhere, Set as default save target, Remove).
   - Then **Add account…**, which has a **Client** dropdown only when more than one OAuth client exists.
2. **OAuth clients:**
   - Rows show label, a truncated `client_id`, and the number of accounts using the client, with a **⋯** menu (Rename, Replace secret…, Remove; Remove is disabled while accounts use it).
   - Then **Import client_secret.json…**.
   - If the Secret Service fallback is active, its warning row (§4.6) appears here.
3. **Saving:** the default target ("*folder* · *email*", **Change…**), `save_format`, `save_container`, `save_subtitles`, `max_active_transfers`, `resume_transfers_on_start`, `staging_dir`.
4. **yt-dlp:** `ytdlp_path` with the detected version ("yt-dlp 2026.10.21" or "Not found"), plus `cookies_from_browser`.
5. **Library:** `frame_thumbnails`, and **Refresh Drive now**.

**Empty state.** If there are no clients, the page shows only the setup card (§4.1).

**Library page.** `roots` (`RootList`) replaces the **Library folder** row.

---

## 9. Build & Code Organization

### 9.1 CMake

```cmake
option(MPVX_ENABLE_CLOUD "Google Drive support (libcurl + glaze)" ON)
if(MPVX_ENABLE_CLOUD)
    find_package(CURL 8.0 REQUIRED)                      # system libcurl
    CPMAddPackage(NAME glaze GITHUB_REPOSITORY stephenberry/glaze VERSION 9.1.0
                  OPTIONS "glaze_BUILD_TESTS OFF" "glaze_ENABLE_FUZZING OFF")
    target_link_libraries(mpvx_cloud PRIVATE CURL::libcurl glaze::glaze)
    target_compile_definitions(mpvx_core PUBLIC MPVX_HAS_CLOUD=1)
endif()
```

- **Separate library.** `mpvx_cloud` is a static library holding `src/cloud/*`. Only `mpvx_cloud` sees glaze includes, and the rest of the app talks to it through `include/mpvx/cloud.hpp`, which has no glaze or curl types.
- **Without libsystemd,** cloud still builds: `FileSecretStore` is used, and the browser opens via `xdg-open`.
- **Without `MPVX_ENABLE_CLOUD`:** no cloud settings or menus. `gdrive://` roots in `config.toml` are kept, so the file round-trips, but they aren't scanned. The problem list says "Google Drive support isn't included in this build."
- **Runtime checks.** `yt-dlp` and `ffmpeg` are checked for at runtime; Save is unavailable or reduced without them (§7.3, §7.6).

### 9.2 JSON Conventions

```cpp
// src/cloud/json.hpp — the only header that includes <glaze/glaze.hpp>; included only by src/cloud/*.cpp
namespace mpvx::cloud::json {
inline constexpr glz::opts kWireRead{.error_on_unknown_keys = false};
inline constexpr glz::opts kWireWrite{};
template <class T> [[nodiscard]] Result<T> read(std::string_view body);   // maps glz::error_ctx → cloud::Error{code, "json: <path>: <msg>"}
template <class T> [[nodiscard]] Result<std::string> write(const T&);
}
```

- Wire DTOs mirror the API exactly. Drive sends int64 values as JSON strings (`size`, `durationMillis`), so they're `std::string` in the DTO and converted with `std::from_chars` when mapping to the domain type.
- All optional API fields are `std::optional<T>`, so a field Google omits is `nullopt`, never zero.
- `tests/test_cloud_json.cpp` greps the `src/cloud/` sources for `read_json(` and fails if it finds any. Every read must go through `json::read` (§2.1, the default-options row).

---

## 10. Security & Privacy

1. **No secret in logs.**
   - `CURLOPT_VERBOSE` is never enabled in release builds.
   - The HTTP layer's debug logger replaces the values of `Authorization`, `refresh_token`, `access_token`, `code`, `code_verifier` and `client_secret`, plus upload `Location` headers, with `«redacted»`.
   - Tokens never appear in URLs (no `access_token=` query strings).
2. **mpv never sees tokens.** `gdrive://` URIs contain only IDs, and watch-later or history entries contain only `gdrive:` keys.
3. **TLS** stays verified (`CURLOPT_SSL_VERIFYPEER` and `VERIFYHOST` are never turned off), with the system CA store.
4. **Loopback listener:** bound to `127.0.0.1` only, accepts one request, requires a matching `state`, has a 5-minute lifetime, and ignores other paths and methods (§4.3).
5. **PKCE S256 always,** even though Desktop clients also send a secret.
6. **Least privilege:** `drive.readonly` + `drive.file` by default. Full `drive` is per-account and opt-in (§7.8).
7. **Untrusted input:** Drive JSON, `yt-dlp` JSON and progress lines, mpv nodes, Drive link URLs and `client_secret.json` are all parsed by total, fuzzed code (§12.4). IDs are checked against the §3.3 charset before being put into URLs, and URL query values are percent-encoded with `curl_easy_escape`.
8. **Processes:** `posix_spawn` with no shell, `--` before URLs, and staging paths built only from opaque IDs (§7.6).
9. **Files:** `cloud-secrets.json` is `0600` and created with `O_EXCL`. Every JSON state file is written atomically (tmp + `fsync` + `rename`).
10. **Data flow:** only `accounts.google.com`, `oauth2.googleapis.com`, `www.googleapis.com` and the sites the user asks yt-dlp to fetch. mpvx has no telemetry and no server.

---

## 11. Edge Cases

| Case | Behaviour |
| :--- | :--- |
| Consent screen left in *Testing* | Sign-in works, then `invalid_grant` after 7 days. The reconnect banner adds: "If this happens every week, publish your app in Google Cloud (setup step 4)." |
| User unticks a scope on Google's consent page | `can_read` / `can_write` reflect what was granted. Missing read: roots and streaming are disabled for the account ("Read access not granted"). Missing write: Save hides that account. |
| Same Google account added twice | Same `permissionId`, so it's a reconnect: the token is replaced and nothing is duplicated (§4.3, step 8). |
| OAuth client deleted in Google Cloud | `invalid_client`. Every account on it goes to `NeedsSignIn` with the client-specific message (§4.4). |
| File trashed or unshared while playing | Already-buffered data plays. The next range request gets `404` and the "no longer available" error. |
| File replaced (new revision) while playing | `Content-Range` total mismatch (§5.3), then "This file changed on Drive". (Revision pinning is v2.) |
| Suspend/resume during playback | Expired token, `401`, single-flight refresh, retry. The user sees at most a short buffering pause. |
| Network drop during playback | Retries for up to 30 s while mpv's cache plays (§5.6), then a playback error. The account goes `Offline`. |
| Video Google hasn't processed yet | No `thumbnailLink` or `videoMediaMetadata`. The probe tiers fill duration and thumbnail lazily (§6.6). |
| Very large Drive (≥ 100 k files) | Progressive pages (§6.3). The index file stays a few tens of MB. Delta syncs stay cheap. |
| `.mkv` uploaded as `application/octet-stream` | Included through the extension classifier (§6.3). |
| Shortcut to a folder outside the root | Included under the shortcut's location. Cycles are cut at depth 8. |
| Live stream or DRM URL passed to Save | Refused before queueing (§7.2). |
| yt-dlp missing or outdated | Save shows "yt-dlp not found". Extraction errors suggest updating (§7.6). |
| Staging disk fills mid-download | The free-space watcher pauses at 512 MiB (`staging_low_space`). Resuming continues with `-c`. |
| App quits mid-upload | The session URI is persisted. At next start a status query resumes from Drive's confirmed offset (§7.7). |
| Upload session older than about a week | `404`/`410`, so a new session starts. A staged file is still on disk; a direct source is re-resolved. |
| Drive storage full mid-upload | `403 storageQuotaExceeded`, then `Failed` with "*email*'s Drive is full". The staged file is kept so Retry needn't download again. |
| Keyring locked at startup | Accounts show "Unlock your keyring". Unlock is requested once, when Drive is first needed, not at launch. |
| Workspace admin blocks the app | Message and per-account client path (§4.7). |
| Second mpvx instance | Read-only transfers (§7.10). Each instance runs its own streams and token providers, so tokens are refreshed independently. |

---

## 12. Testing & Verification

**Endpoint injection.** `CloudEndpoints` is injectable, so every networked component is tested against **`tests/support/fake_google.{hpp,cpp}`**: an in-process HTTP/1.1 server on `127.0.0.1:0`. It implements:
- the token endpoint (`authorization_code`, `refresh_token`, injectable `invalid_grant` and `invalid_client`)
- `about`, `files.list` (pagination, `incompleteSearch`), `files.get` (+ `alt=media` with `Range`/`206`/`416`), `files.copy`, `drives.list`, `changes.*`
- resumable uploads (`308` + `Range`, status queries, session expiry)
- injectable faults: `401`, `403 reason`, `429`, `5xx`, connection reset, slow trickle

### 12.1 Unit Tests (`tests/test_cloud_*.cpp`)

| Area | Cases |
| :--- | :--- |
| `links` / `CloudUri` | Every §3.3 form round-trips. The four Drive link shapes parse (§5.7). Charset violations are rejected. Fuzz-derived regressions. |
| PKCE | RFC 7636 Appendix B vector: verifier `dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk` → challenge `E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM`. Generated verifiers are 43–128 characters from the unreserved set. |
| OAuth listener | Correct callback succeeds. Wrong `state` aborts. Other paths and methods get 400 and the listener keeps waiting. Timeout. Cancel. |
| `TokenProvider` | 50 concurrent `access_token()` calls cause exactly 1 refresh. Monotonic-clock expiry (fake clock). `invalid_grant` → `NeedsSignIn`. `invalid_client` fans out to every account on the client. |
| Secret store | `FileSecretStore`: mode `0600`, `O_EXCL`, atomic replace. `DbusSecretStore`: against a private `dbus-daemon --session` with a minimal fake `org.freedesktop.Secret.Service` (locked collection + prompt path). |
| JSON | Every DTO reads a recorded fixture (`tests/data/cloud/*.json`). Unknown keys are ignored. Type mismatches are rejected. Write → read round-trip. The `read_json(` grep check (§9.2). |
| Drive tree | Two-query build. Multi-parent files. Shortcut resolution and cycle cut. Subtree selection per root kind. Applying `changes.list` (add, move, trash, delete, folder re-parent). Token saved together with the index. |
| `DriveStream` | Slow-start window sizes. Seek inside and outside the buffer. 2-way parallel prefetch on starvation. `Content-Range` mismatch → error. `200`-for-offset → error. Cancel unblocks the reader within 50 ms. 401 → refresh → continue with no read error. |
| Upload | Known and unknown size. Continues from the server's `Range` (not the sent offset) after `308`. Status query after reset. Session expiry → new session. 256 KiB alignment of every chunk except the last. |
| yt-dlp | `plan_transfer` over fixtures (single https → Direct; `requested_formats` / m3u8 / DASH → Staged; live and DRM refused). The `mpv ytdl json-subprocess-result` node → `InfoDict`. Progress-line parser (valid, truncated, garbage). argv construction always puts `--` before the URL. A fake `yt-dlp` script (`tests/support/fake-yt-dlp`) emits fixture JSON, progress and exit codes. |
| Transfer queue | State machine transitions. Crash recovery (in-flight → `Paused`). Retry backoff schedule. `flock` makes a second instance read-only. 7-day pruning. |
| Config | `library.root` → `roots` migration. `RootList` duplicate and nesting rejection. `CloudConfig` round-trip. Builds without cloud keep `gdrive://` roots. |

### 12.2 Integration Tests

- **libmpv + `gdrive://` + `fake_google`:**
  - Serve a real test clip (`tests/data/clip.mkv`, which also provides the EBML cover probe input).
  - Play it, seek to 10 / 50 / 90%, and check `time-pos` advances.
  - Inject a `401` mid-play and check playback continues.
- **Library scan over a fake Drive** with 3 roots (local + `folder/` + `shared-with-me`): shelves, thumbnails from tier 0, Continue Watching across sources.

### 12.3 Headless Slint UI Tests (same harness as [tests/test_settings_ui.cpp](../tests/test_settings_ui.cpp))

- **Settings › Cloud:**
  - With no clients, only the setup card shows.
  - Import validation messages (web client, malformed JSON).
  - Account rows reflect state chips.
  - **Remove** shows the danger confirmation.
- **`RootList` row:** add, remove and duplicate rejection, plus the Drive-root icon and avatar badge.
- **Drive folder browser:** navigation, breadcrumbs, `Enter`/`Backspace`/`Esc`, save mode shows **New folder**.
- **Transfers popover:** row actions per state, two-segment progress for staged transfers, the pill hidden when the queue is empty.
- **Reconnect banner** on a `NeedsSignIn` root.

### 12.4 Fuzzing (Same Built-In Driver + AFL++ Setup as [Configuration UI Spec §7.2.2](configuration-ui-spec.md))

Targets:
- `fuzz_cloud_json_<dto>`: one per wire DTO, seeded with the fixtures
- `fuzz_drive_link`
- `fuzz_cloud_uri`
- `fuzz_ytdlp_progress`
- `fuzz_oauth_callback`: the raw HTTP request bytes T8 receives

Acceptance: 24 h with 0 crashes and 0 hangs under ASan + UBSan, and ≥ 90% line coverage of the targeted parsers.

### 12.5 Manual QA (Real Google Accounts)

1. A fresh GCP project following §4.1 exactly. Record any console URL or label that has drifted.
2. Two personal accounts plus one Workspace account. Confirm each account fails on its own (revoke one at `myaccount.google.com/permissions` and check only that account shows the banner).
3. Stream a 4K HEVC remux (≥ 60 Mbps) and a 1080p MP4 from Drive. Measure time to first frame and seek latency (§13 exit criteria).
4. Save a YouTube video (staged), a direct MP4 URL (direct), and a 20-entry playlist. Kill mpvx mid-upload and confirm it resumes.
5. Drive link `files.copy` across accounts.

---

## 13. Phased Implementation Plan

### Phase 0: Library roots refactor + Drive spike
- **Ships:** `roots[]`, the `RootList` row, `LibrarySource`/`LocalSource`, and the migration (§6.1–6.2). No behaviour change for single-root users. Local multi-root is a user-visible win on its own.
- **Spike** (throwaway branch, hand-pasted token, `http-header-fields`): check every documentation-derived assumption against a real account.

| ID | Verify | If false |
| :--- | :--- | :--- |
| P0-V1 | `alt=media` honours `Range` → `206` with correct `Content-Range` | Not expected. If it fails, stop and reassess. |
| P0-V2 | Desktop client + loopback `http://127.0.0.1:<port>` + PKCE + `client_secret` exchange works | Adjust §4.3 |
| P0-V3 | `cache=auto` doesn't enable the demuxer cache for `stream_cb` streams | Drop the explicit `cache=yes` (§5.2) |
| P0-V4 | A user-level `changes.list` with `includeItemsFromAllDrives` reports shared-drive changes | Per-`driveId` tokens (§6.4) |
| P0-V5 | `thumbnailLink` needs the Bearer header for private files, and `=s320` resizing works | Adjust tier 0 (§6.6) |
| P0-V6 | `drive.file` can create a file whose parent is a user-created folder | If not, keep the `Full` upgrade path (§7.8); if so, remove it |
| P0-V7 | Single-connection `alt=media` throughput vs a 60 Mbps remux | Tune window and parallelism defaults (§5.3) |
| P0-V8 | `appProperties has {…}` query works under `drive.readonly` + `drive.file` for app-created files | Dedupe via a local `transfers.json` index only |

### Phase 1: Cloud foundation
- CMake `MPVX_ENABLE_CLOUD`, glaze via CPM, the libcurl RAII and `CurlMultiLoop`, `CloudEndpoints`, `json.hpp`, the DTOs with fixtures, and `fake_google`.
- OAuth (PKCE, listener), `TokenProvider`, both secret stores, the accounts registry and state machine.
- Settings › Cloud: setup card, client import, accounts section.
- **Exit:** sign in to 2 accounts, restart, and both are still `Connected` without the browser. All §12.1 auth, secret and JSON tests pass.

### Phase 2: Streaming
- `DriveStream` (§5) registered on all handles, `force-media-title`, Open Drive Link, sidecar subtitles (via `files.list` until P3's index exists).
- **Exit:**
  - median time to first frame ≤ 1.5 s on a 100 Mbps link
  - median seek-to-frame ≤ 1.0 s
  - a 2-hour playback with a forced token expiry shows no error
  - §12.2 libmpv integration passes

### Phase 3: Drive library roots
- `DriveIndex` (two-query build, on-disk cache, delta sync), `DriveSource`, thumbnail tiers 0–2, the Drive folder browser, sidebar icons and badges, availability states, watch-history routing.
- **Exit:**
  - a 10 000-video Drive shows its first shelf ≤ 2 s after a cold start with the cache present, and ≤ 6 s without it
  - a delta sync with no changes costs 1 API call per corpus
  - T0 frame times are unchanged (`SLINT_DEBUG_PERFORMANCE`)

### Phase 4: Save to Drive
- yt-dlp spawning and parsing, `plan_transfer`, direct and staged executors, resumable uploads, metadata and dedupe, embedded subtitles, playlists, `files.copy`, `TransferQueue` persistence, the transfers popover, notifications.
- **Exit:** §12.5 items 4–5 pass, including resuming after kill -9 in each state.

### Phase 5: Verification
- 24 h fuzzing (§12.4), the full manual QA (§12.5), and the as-built checklist (§14).

---

## 14. As-Built Verification Checklist (Post-Implementation)

Status as of 2026-11-22. `[x]` = verified by an automated test in this repository; `[~]` = implemented, automated coverage partial, manual check outstanding; `[ ]` = not yet verified.

| # | Requirement | Verification | Status | Notes |
| :- | :--- | :--- | :---: | :--- |
| 1 | No credentials shipped. BYO client imported from `client_secret.json` | `client_secret.json import validation`, `Settings › Cloud: import validation messages` | `[x]` | No client ID or secret exists anywhere in the source tree. |
| 2 | Multiple accounts. Failures are isolated per account | `Sign-in, restart and removal against fake Google` (invalid_grant / invalid_client paths) | `[~]` | Isolation is tested with one account per client. QA §12.5.2, with two real accounts, is still outstanding. |
| 3 | Refresh tokens and client secrets only in Secret Service (or the `0600` fallback) | `FileSecretStore: 0600, atomic replace, CRUD`, `DbusSecretStore against a fake Secret Service`, registry and `cloud-accounts.json` checks in the sign-in test | `[x]` | Not yet run against the real oo7-daemon. |
| 4 | No token in logs, mpv properties, URLs or history | `redact_for_log` in the HTTP layer; tokens are only ever sent in headers or form bodies; `gdrive:` history keys (`Watch-history keys for Drive files drop the account`) | `[~]` | Still needed: a manual `mpv --msg-level=all=trace` capture review. |
| 5 | T0 does no network, D-Bus secret or spawn calls | Code review: every `CloudService` method posts work to `io_`, the sign-in thread or the transfer workers. "Open in Drive" and the console links use `cloud::open_external` on a detached thread. | `[~]` | Still needed: an `strace` check on the T0 thread ID. |
| 6 | `gdrive://` registered on every mpv handle; seek and refresh are seamless | `libmpv plays and seeks a gdrive:// file, surviving a 401`, `DriveStream recovers from 401 and transient failures` | `[x]` | P2 exit metrics need a real account. |
| 7 | Drive roots sit next to local roots; Continue Watching mixes them | `Library scan mixes local and Drive roots`, `Multi-root scan: …`, `RootList shows Drive roots with the cloud glyph` | `[x]` | |
| 8 | Tree built from flat queries; idle delta sync = 1 call per corpus | `Two-query build, delta sync and cache` (request counter) | `[x]` | |
| 9 | Thumbnail tiers 0–2 with lazy, viewport-only frame grabs | Tier 1 is covered by `DriveRangeReader serves the cover probe`. Tiers 0 and 2 are wired in `LibraryService::thumb_worker_loop`. | `[~]` | No end-to-end thumbnail test against fake_google yet. |
| 10 | Direct and staged saves; resume after kill in every state | `Transfer queue: direct save …`, `… staged save …`, `… Drive link copies …`, `… crash recovery …`, `Resumable upload: …` | `[~]` | Resume after a real `kill -9` is part of QA §12.5.4. |
| 11 | Live and DRM refused; `--` before every URL | `plan_transfer chooses Direct or Staged and refuses live and DRM`, `Command lines always put -- before the URL` | `[x]` | |
| 12 | glaze only in `src/cloud/*.cpp`; every read uses `kWireRead` | `Every JSON read in src/cloud goes through json::read` (greps `src/cloud` and `include/`) | `[x]` | |
| 13 | Parsers total and fuzzed | 12 new fuzz smoke tests (`mpvx_fuzz_cloud_json_*`, `_drive_link`, `_cloud_uri`, `_ytdlp_progress`, `_oauth_callback`) | `[~]` | The 24 h AFL++ run is outstanding. |
| 14 | Builds and runs with `MPVX_ENABLE_CLOUD=OFF`; `gdrive://` roots preserved | The `build/nocloud` build and its test run. Roots stay in config.toml because `library.roots` validation lives in core (`cloud_uri.cpp`). | `[x]` | No CI matrix job yet; checked locally. |

---

## 15. Future Work (v2)
1. **Clip to Drive:** mpv `dump-cache <a> <b> <tmp>` of an A-B range, uploaded through the transfer queue (a new `kind = "clip"`).
2. **Offline pinning:** keep a local copy of chosen Drive videos. `DriveSource` then serves local bytes when they're pinned.
3. **Upload local files to Drive:** a local source for the transfer queue.
4. **Revision pinning:** read `revisions/<headRevisionId>?alt=media`, so a replaced file never interrupts playback.
5. **Encrypted Secret Service session:** `dh-ietf1024-sha256-aes128-cbc-pkcs7` instead of `plain`.
6. **Flatpak:** `org.freedesktop.portal.Secret` (an app-specific master secret) plus a portal-based loopback alternative.
7. **More cloud providers** behind the same `LibrarySource` + `stream_cb` design (OneDrive, WebDAV, SMB).
8. **Adaptive prefetch:** learn per-account throughput and bitrate to size windows and parallelism automatically.

---

## 16. As-Built Notes (Deviations and Open Items)

Recorded on 2026-11-22, when the implementation landed.

1. **Thread model.** T6 is a 2-thread executor running blocking libcurl calls. Each thread reuses one thread-local easy handle, so connections stay alive. The spec's single `curl_multi` loop was not built. Token refreshes run single-flight on the first caller's service thread, not on T6. Both preserve the §3.2 invariants: no I/O under the token mutex, and none on T0.
2. **Secret Service.** `DbusSecretStore` opens one sd-bus connection per call, on the calling thread (invariant 2). The keyring unlock prompt is handled when Drive first needs a token, which is at startup if any account exists.
3. **P0 assumptions not yet checked against live Google** (§13). The code follows these defaults:
   - V3: `cache=yes` per file for `gdrive://`.
   - V4: every shared-drive root keeps its own corpus token (`drive:<id>`), so the outcome of V4 doesn't matter.
   - V5: tier-0 thumbnails are requested with the Bearer header, and the link is re-fetched once if it has expired.
   - V6: the "Allow saving anywhere" (`Full` scope) path is kept. User folders show "Needs full Drive access" in save mode.
   - V8: dedupe uses the `appProperties has {…}` query.
   - The throwaway spike script is at `/tmp/claude-1000/-var-home-anon-projects-mpvx/e67a356a-fd75-4430-8c3d-6f09a13c3d98/scratchpad/drive-spike/spike.py` (scratchpad, not committed).
4. **UI simplifications.**
   - The reconnect prompt is one glass banner over the library rather than one per shelf header.
   - The avatar badge on Drive roots is 10 px on the 15 px glyph.
   - Desktop notifications go through the portal when the window is minimized, because Slint has no window-focus query. Otherwise an in-app toast is shown.
   - "Play anyway" for files Google flagged works as follows: the error toast says to open the file again, and the file ID is acknowledged for the session.
5. **Index scope.** The candidate query also fetches images named `cover`, `poster` or `folder`, so the tier-1 sidecar can be found in the index.
6. **Account removal.** Generated thumbnails are keyed by a hash and can't be attributed to an account, so they're left for **Clear thumbnail cache**.
7. **Save current media.** Player menu › Save to Drive queues immediately. The dialog opens only for a duplicate or an error.

