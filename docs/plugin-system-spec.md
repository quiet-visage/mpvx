# Plugin System (Out-of-Process JSON-RPC): Supervisor, Sandbox, Distribution & Google Drive Extraction — Technical Specification

> **Document Status:** `IN IMPLEMENTATION` (hardened 2026-12-22). Phases 0 to 4 are implemented on the branch `plugin-system`, except for the checks with a real Google account; what was found and changed on the way is in §30, tagged **[I-n]**. Decisions marked **(owner)** in §1.3 are settled; the rest are proposals to review. Open questions are in §21 and §29. Amendments from hardening are tagged **[H-n]** and listed in §23.  
> **Related Specs:** [Google Drive Spec](https://github.com/quiet-visage/mpvx-plugin-gdrive/blob/main/docs/google-drive-spec.md) · [Android Port Spec](android-port-spec.md) · [Configuration UI Spec](configuration-ui-spec.md) · [Video Picker UI Spec](video-picker-ui-spec.md) · [Playlists & Queue Spec](playlists-queue-spec.md)  
> **Target Toolchain & Dependencies:** C++26 with static reflection (GCC `16.2.1`; clang-p2996 for Android), Slint `1.19.0`, `libmpv` 2.5, libcurl ≥ 8, OpenSSL, glaze 9.1.0 (all already used by `mpvx_cloud`). **New, runtime, Linux only:** `bubblewrap`, a required dependency of mpvx packages **[H-48]** (§16); 0.12.0 or later is recommended **[H-1]** (§7.1).

This specification adds **plugins** to **mpvx**. A plugin is a separate program, written in any language, that mpvx starts, supervises and isolates. The two exchange JSON-RPC messages over the plugin's stdin and stdout. Plugins are published on GitHub.

It also moves **Google Drive** out of the main program. Drive becomes a plugin in its own repository, still installed with mpvx and enabled by default. An **MCP** plugin, which lets AI assistants control mpvx, is the second official plugin. A small Python example ships in this repository.

It changes:
- `mpvx_cloud` (`src/cloud/`) is split. Generic parts become host services in this repository, and Google-specific parts move to the Drive plugin (§13.1).
- The hard-coded `gdrive://` checks in the core become a table of URI schemes (§3.4).
- `[cloud]` in `config.toml` becomes `[plugin-gdrive]` (§13.3).
- [Android Port Spec §7](android-port-spec.md) will run Drive as an in-process plugin (§13.5).

---

## 1. Goals & Non-Goals

### 1.1 Goals
1. **A plugin can't hurt playback.** A plugin that crashes, hangs or floods mpvx never blocks the GUI, stops the video or takes mpvx down.
2. **Small plugins stay small.** A useful plugin is one file and needs no SDK. The example (§15) is 22 lines.
3. **Isolated by default.** A plugin sees its own files and what the user approved, enforced by the operating system rather than by convention.
4. **No visible loss for Drive users.** After the split, accounts, library folders, history, playlists and unfinished transfers carry over without signing in again.
5. **One Drive codebase for Linux and Android.**
6. **Pay only for what runs.** A plugin starts when it's first needed. With no third-party plugins installed, mpvx makes no plugin-related network requests.

### 1.2 Non-Goals (v1)
- Plugins that draw their own UI. Slint is compiled into mpvx, so plugins describe content and mpvx draws it (§10.4).
- Plugins that filter video or audio frames. mpv scripts and filters cover this.
- Plugins that use the GPU, open their own windows or play audio from inside the sandbox (§7.6).
- Hooks that can veto or delay a host action ("before load"). Plugins observe, request and provide.
- Raw mpv commands or properties. mpv's command set includes `run`, which starts any program, so passing it through would bypass every permission.
- Installing plugins on Android (§13.5).
- Windows and macOS. The transport is portable; the sandbox isn't.
- Paid plugins, ratings, or a web storefront.

### 1.3 Resolved Decisions (2026-12-22)

| # | Question | Decision | Where specified |
| :--- | :--- | :--- | :--- |
| 1 | In-process or out-of-process? | **(owner)** Out of process, JSON-RPC. | §5 |
| 2 | Where are plugins hosted? | **(owner)** GitHub. A reviewed index repository pins each version by SHA-256. | §11 |
| 3 | First official plugins? | **(owner)** Google Drive and MCP, plus a very simple example in this repository. | §13–§15 |
| 4 | Is Drive on Android still planned? | **(owner)** Yes. So Drive **stays in C++** and is linked in-process on Android, using the same messages. | §13.5 |
| 5 | What if the system can't isolate a plugin? | **(owner)** Refuse to run it. The user can override this per plugin. ~~**[H-49] (owner)** Exception: plugins that ship with mpvx (Google Drive) run anyway, with a visible note.~~ (I-83) | §7.4 |
| 6 | Is Drive optional after the split? | ~~**(owner)** Decoupled, but installed with mpvx and **enabled by default**.~~ **(owner, 2026-12-28)** Not part of mpvx at all: an optional plugin that the user installs (I-83). Its process starts only once Drive is used. | §11.2, §13 |
| 7 | Transport | **The plugin's stdin/stdout, one JSON object per line.** Nothing to configure, no socket to secure, and it can be tested from a shell. | §5.1 |
| 8 | Do video bytes cross the connection? | **No.** The plugin returns a URL and headers; mpvx fetches the bytes. Playback continues if the plugin dies. | §8 |
| 9 | How does the library read a remote source? | **From a local mirror.** The plugin pushes pages of changes. The scanner never waits on a plugin. | §9 |
| 10 | Sandbox | **bubblewrap**, with an empty environment and no access to the home folder. | §7 |
| 11 | Build order | **Example, then MCP, then Drive.** Drive needs far more API than the other two, so the base is proven first. | §20 |
| 12 | Example plugin | **Chapter skipper in Python.** Discord Rich Presence needs an account, a registered application and a running Discord, so it is harder to test. | §15 |
| 13 | What can a plugin reach beyond playback and the library? | **(owner)** ~~Three narrow permissions: read the playing video, add subtitles, and talk to Discord.~~ **[H-47]** Two narrow permissions: **read the playing video, and add subtitles.** mpvx does the work in each case, so the sandbox stays closed. | §10.6, §10.7 |
| 14 | Can isolation be turned off on systems where it works? | **(owner)** **Only for unlisted and development plugins.** Plugins from the index always run isolated there. | §7.4 |

---

## 2. Evidence

- **Machine:** Fedora 45, kernel 7.3.6, `g++` 16.2.1, bubblewrap 0.13.1, Python 3.15.2, OpenSSL 4.0.3. **[H-2]** This is a Toolbx container, not the host system, so nothing here has been measured outside a container yet.
- **Recorded:** 2026-12-22, with throwaway probes. Not measured on other distributions (§20, P0-V2). The probes of typical plugin needs came after the first draft and changed §4.2, §7 and §10.

### 2.1 Transport and JSON

| Probe | Result | Consequence |
| :--- | :--- | :--- |
| glaze envelope with raw `params`, `-std=c++26 -freflection` | ✅ Two-step decode works: envelope first, then `params` by method. Unknown keys ignored. | One envelope type; typed structs per method. |
| Malformed input: plain text, wrong type, 200 000 × `[` | ✅ All rejected with an error, no crash | A stray `print()` can be logged instead of being fatal (§5.1). |
| **[H-3]** Lines glaze accepts by default: text after the object, two objects on one line, a repeated key | ❌ **Accepted.** The rest of the line is silently dropped; the last repeated key wins. ✅ Rejected with `validate_trailing_whitespace = true`. | That option is required (§5.1). |
| **[H-3]** `"result": null`, read into a `std::optional` | ❌ **Looks the same as no `result` at all.** ✅ Told apart with a plain `glz::raw_json`. | The example plugin answers `shutdown` with exactly this, so the envelope must not use `optional` for `id`, `params`, `result` or `error`. |
| **[H-3]** Invalid UTF-8, a lone surrogate, `1e999`, `NaN`, `-1` or `1.0` for an unsigned integer | ✅ All rejected. `\u0000` is accepted. | Text can contain a NUL character, so §5.1 rejects it. |
| Round trip, C++ glaze host ↔ Python plugin (20 000 calls) | p50 **15.7 µs**, p99 29.7 µs | JSON is fast enough. No binary encoding. |
| Round trip, C++ glaze host ↔ Go plugin | p50 **10.1 µs**, p99 23.9 µs | |
| Library page of 1 000 items | 179 KB, parsed in **169 µs** | 100 000 items take about 17 ms of parsing in total (§9). |
| Bulk bytes, Go ↔ Go: base64 in JSON vs raw pipe | 106 vs 1 030 MiB/s | Base64 could keep up with a 100 Mbit/s video, so speed isn't what decides §8. Surviving a plugin crash is. |
| Compile cost, one unit with glaze at `-O2` | ⚠️ 17.3 s, 723 MB | Keep the existing rule: glaze only in `.cpp` files of one library. |

### 2.2 Processes and Sandbox

| Probe | Result | Consequence |
| :--- | :--- | :--- |
| Start to first reply (30 runs, Go host) | Go: 1.2 ms, 4.5 ms sandboxed. Python: 17 ms, 20 ms sandboxed. | Starting on demand is unnoticeable. |
| Inside the sandbox, network off | ✅ No home folder, no `/etc/passwd`, no session bus, only `LANG`, `PATH`, `PWD` set, 2 visible processes, plugin folder read-only, state folder writable, "Network is unreachable" | The §7.1 command line does what it claims. |
| Unix socket created inside, connected to from outside, network off | ✅ Works through a shared folder | The MCP plugin needs **no network permission** (§14). |
| `SIGKILL` to `bwrap` while a detached grandchild ignores `SIGTERM` and `SIGHUP` | ✅ The grandchild dies too | One signal cleans up everything. No process-group handling. |
| `SIGTERM` to `bwrap` | ❌ **The plugin never sees it.** `bwrap` exits and the plugin is killed outright. | Graceful stop must be a message plus closing stdin (§6.4). `SIGTERM` isn't used. |
| `bwrap --die-with-parent` started from a thread that then exits | ❌ **The plugin is killed when that thread exits**, though mpvx is still running | Plugins are spawned only from the long-lived T9 thread (§3.3). |
| **[H-4]** The same, when the thread or mpvx dies *before* `bwrap` has set this up (a window of about 2 ms) | ❌ **The plugin survives.** 10 of 10 runs, with a parent killed right after spawning. ✅ 0 of 20 when the launcher sets the death signal and then checks its parent. | `mpvx-plugin-launch` does both (§7.1). |
| **[H-4]** A descriptor opened without `O_CLOEXEC` | ❌ **Visible inside the sandbox.** ✅ Gone when the launcher calls `close_range(3, ~0U, 0)`. | libmpv, Slint and GPU drivers open their own, so the launcher closes them all (§3.3). |
| **[H-4]** Writing to a pipe whose reader has exited | ❌ **`SIGPIPE` kills the writer.** mpvx doesn't handle this signal today. | Goal 1 depends on §3.3, invariant 5. |
| **[H-4]** Custom headers in libcurl, with a redirect to another host | ❌ Every header except `Authorization` and `Cookie` is **sent to the other host**. ❌ A line break in a value **adds headers**, including `Host` and `Range`. | §8.2 checks values and handles redirects itself. |
| `/etc/resolv.conf` | A symlink that points outside `/etc` (here `/run/host/etc/resolv.conf`, which is specific to Toolbx **[H-2]**) | Bind its resolved target, or name lookups fail (§7.1). |
| `ffmpeg` with only `/usr` visible | ❌ **Doesn't start:** `libjack.so.0` isn't found, because only `/etc/ld.so.cache` says which folder it is in. ✅ Starts once that file is visible. | Bind `/etc/ld.so.cache`. 14 programs in `/usr/bin` are also links into `/etc`, so bind `/etc/alternatives` too. |
| Python plugin importing its own second file | ❌ Fails with `python3 -I`. ✅ Works with `-E -s`, which still ignores `PYTHON*` variables and the user's packages. | Plugins run with `-E -s` (§4.2). |
| Network on: what is reachable on this computer | ❌ Services on `127.0.0.1` **and abstract Unix sockets**, a kind of local socket that X11 can use | Say so in the permission text. Block the sockets with Landlock (§7.1). |
| Landlock's abstract-socket scope, set just before `bwrap` starts | ✅ Those sockets are refused; `bwrap` and sockets in shared folders still work | `mpvx-plugin-launch` (§7.1) |
| Giving a plugin an open, read-only file handle | ❌ **Unsafe.** The sandboxed plugin reopened it through `/proc/self/fd` for writing and overwrote the file. | mpvx reads the file and sends the bytes (§10.6). Handles to the user's files are never passed. |
| ~~Socket made by mpvx in the shared folder, found through `XDG_RUNTIME_DIR`, network off~~ | ~~✅ Works. Tested with a stand-in, not with Discord itself.~~ | ~~The Discord relay (§10.8)~~ **[H-47]** Removed |
| GPU and sound devices, desktop sockets, the playing file | Not visible | §7.6 |
| Ed25519 sign, verify, and verify after tampering | ✅ Tampered file rejected | The index signature needs no new dependency (§11.3). |

### 2.3 Existing Seams

| In the code today | Used for |
| :--- | :--- |
| `AppPorts::source_factory` and `AppPorts::register_protocols` ([src/app/app_run.hpp](../src/app/app_run.hpp)). Android's file source already uses the first. | Plugin library sources and stream schemes plug in here. |
| `LibrarySource` ([include/mpvx/library_source.hpp](../include/mpvx/library_source.hpp)) | Implemented once, generically, over the mirror (§9). |
| `DriveStream` (`src/cloud/drive_stream.hpp`): windows, prefetch, retry | Becomes the generic remote stream (§8). |
| Unknown tables in `config.toml` are kept as they are | Settings of a removed plugin survive (§10.3). |
| `config.toml` allows **one** level of `[table]`, with names up to 64 bytes | Plugin tables are `[plugin-<id>]`, not `[plugins.<id>]`. |
| `gdrive` checks: 20 lines in `src/library.cpp`, plus `config.cpp`, `watch_history.cpp`, `player.cpp`, `queue_builder.cpp`, `settings_controller.cpp`; 12 `MPVX_HAS_CLOUD` lines in `app_run.cpp` | Replaced by the scheme table (§3.4). |

### 2.4 Rejected Alternatives

| Alternative | Why rejected |
| :--- | :--- |
| **Shared libraries (`dlopen`)** | A crash takes mpvx down, nothing can be isolated, and C++ has no stable ABI to build against. |
| **WebAssembly** | Good isolation, but adds a runtime, needs a custom interface for networking and files, and rules out plain Python. **[H-46]** It also can't run yt-dlp or ffmpeg. |
| **mpv Lua/JavaScript scripts** | Unrestricted, and unaware of mpvx's library, queue and settings. |
| **mpv's own `input-ipc-server`** | Exposes `run` and every property to anyone who can open the socket. |
| **A socket or local HTTP server** | Needs a port or path, authentication and cleanup. A child's stdin/stdout needs none of these. |
| **D-Bus** | Not on Android, and the sandbox deliberately hides the session bus. |
| **MessagePack, Protobuf, gRPC** | Harder to write and debug by hand. §2.1 shows nothing to gain. |
| **`Content-Length` framing (as in LSP)** | JSON never contains a raw newline, so lines are enough and simpler for script authors. |
| **Shared memory for video bytes** | Hard to use from Python, and lets a plugin change data while mpvx reads it. Unnecessary when bytes don't cross at all. |
| **Rewriting Drive in Go** | Discards working code and 69 test cases, and Android would need it linked in-process anyway. |
| **[H-46]** **Landlock and seccomp instead of `bwrap`** | The only serious alternative. A probe ran yt-dlp and ffmpeg and blocked the home folder, the network and signals to mpvx, without a package or user namespaces. But only Linux 7.1 or later can also block Unix sockets with a path. Before that, a plugin reaches the session D-Bus, and through it can start programs outside the sandbox. A plugin also sees whether any file exists and how big it is, and programs it leaves behind aren't killed. A possible fallback later (§22). |
| **[H-46]** **Shipping our own `bwrap`** | ~~Ubuntu's AppArmor profile is for `/usr/bin/bwrap`, so a copy elsewhere would probably be blocked. Not tested.~~ **[H-48]** Possible with the profile in §16, but it gains little: a package can require the system's `bubblewrap`, which the distribution keeps updated. A copy would only help people who install mpvx without a package. |
| **[H-46]** **Firejail** | Installed setuid root, so a bug in it can give root access. Not tested. |
| **[H-46]** **nsjail, `systemd-run --user`** | Need the same user namespaces that Ubuntu restricts. Not tested. |
| **[H-46]** **Podman, gVisor** | Too large a requirement for small desktop plugins. Not tested. |

---

## 3. Architecture

### 3.1 Overview

```mermaid
flowchart LR
    subgraph MPVX["mpvx process"]
        T0["T0: GUI"]
        T9["T9: PluginHost I/O<br/>spawn, pipes, timers"]
        T10["T10: mirror writer"]
        MIR["RemoteIndex (mirror)"]
        STR["RemoteStream<br/>(HTTP range reader)"]
        T3["T3: library scanner"]
        MPV["libmpv"]
    end
    subgraph SB1["bwrap: gdrive (network)"]
        GD["mpvx-gdrive"]
    end
    subgraph SB2["bwrap: mcp (no network)"]
        MC["mpvx-mcp"]
    end
    T9 <-- "JSON lines" --> GD
    T9 <-- "JSON lines" --> MC
    T9 --> T10 --> MIR
    T3 -- "reads" --> MIR
    MPV -- "read / seek" --> STR
    STR -- "source.open / source.renew" --> T9
    STR -- "range GET" --> NET["googleapis.com"]
    GD -- "Drive API" --> NET
    T9 -- "post" --> T0
```

### 3.2 Components & Files

```
sdk/cpp/                          mpvx::plugin_sdk: shared by the host and C++ plugins
  channel.{hpp,cpp}               Line framing, envelope, request/response matching, cancellation
  transport.hpp                   Transport interface: PipeTransport, InProcessTransport (§13.5)
  json.hpp                        glaze options and read/write helpers (from src/cloud/json.hpp)
  http.{hpp,cpp}                  libcurl wrapper (from src/cloud/http.*)
  process.{hpp,cpp}               run_process (from src/cloud/ytdlp.cpp)
include/mpvx/plugin.hpp           PluginHost facade; no glaze or curl types
include/mpvx/remote_uri.hpp       SchemeTable (§3.4); no dependencies, always built
src/plugin/                       mpvx_plugin library
  host.cpp  supervisor.cpp        T9 loop; per-plugin state machine (§6)
  manifest.cpp  registry.cpp      mpvx-plugin.json; plugins.json (§4, §11.5)
  sandbox.cpp                     bwrap command line (§7)
  launch_main.cpp                 mpvx-plugin-launch: sets the Landlock scope, then runs bwrap (§7.1)
  wire/*.hpp                      One struct per method (§5.6)
  api_player.cpp  api_library.cpp  api_ui.cpp  api_auth.cpp  secret_store.cpp
  api_media.cpp                       Reading the video, subtitles (§10.6, §10.7)
  remote_index.cpp  remote_source.cpp  remote_stream.cpp
  index_client.cpp  installer.cpp  Signed index, download, unpack (§11)
src/app/plugin_controller.{hpp,cpp}   Settings › Plugins, consent, prompts, jobs
ui/components/settings/plugins-page.slint, plugin-page.slint
ui/components/{plugin-consent,plugin-form,remote-browser,jobs-popover}.slint
examples/plugins/chapter-skipper/     The example (§15)
```

**Dependency rule.** `mpvx_core` doesn't depend on `mpvx_plugin`, just as it doesn't depend on `mpvx_cloud` today. The app connects them in `app_run.cpp`.

### 3.3 Threads (Additions to [Google Drive Spec §3.2](https://github.com/quiet-visage/mpvx-plugin-gdrive/blob/main/docs/google-drive-spec.md))

| Thread | Owner | Allowed | Forbidden |
| :--- | :--- | :--- | :--- |
| **T9: Plugin I/O** | `PluginHost::io_thread_`, alive until shutdown | `epoll` on every plugin pipe, pidfd and timer; `posix_spawn`; decoding; calling `Player`'s asynchronous methods; reading library snapshots | Waiting for T0, for mpv, or for a plugin's reply |
| **T10: Mirror writer** | `PluginHost::writer_` | Applying library pages, writing mirror files, unpacking downloads | Touching the GUI |
| **T11: Media reader** | `PluginHost::reader_`, started on first use | Reads for `player.read` (§10.6), which can wait on a disk or the network; writing subtitle files | Touching the GUI, waiting for a plugin |

**Invariants** (added to the existing ones):
1. **T0 never waits for a plugin.** Every call to `PluginHost` from T0 posts work and returns.
2. **All plugins are spawned on T9**, because `bwrap` dies with the thread that started it (§2.2).
3. **Threads that may block already** (mpv's stream thread, thumbnail workers) can wait for a reply, always with a deadline (§5.5).
4. Every descriptor mpvx opens has `O_CLOEXEC`. `bwrap` hands inherited descriptors to the plugin. **[H-6]** mpvx can't promise this for descriptors opened by libmpv, Slint or a GPU driver, so `mpvx-plugin-launch` also closes everything above 2 before it runs `bwrap`.
5. **[H-6] A write to a dead plugin never raises `SIGPIPE`.** The plugin's stdin is one end of a `socketpair`, written with `MSG_NOSIGNAL`. mpvx doesn't change the signal's handling for the whole process, because the libraries it loads may rely on it.
6. **[H-6] No mpv calls from a stream callback.** libmpv documents that calling it from `open`, `read` or `seek` on the same handle deadlocks. The title is set from T9 with an asynchronous call. (Today's `open_stream` makes that asynchronous call inside `open`; it is moved.)
7. **[H-6] Quitting unblocks mpv first.** mpv can't cancel a stream that is still opening: `cancel_fn` exists only after `open` returns. So the first step of quitting is `PluginHost::begin_shutdown()`, which fails every pending and new request with `unavailable`. Then the thumbnail handles and the player are destroyed, then the plugins stop (§6.4).

### 3.4 URI Schemes

`SchemeTable` replaces `is_gdrive_uri()` and the literal `"gdrive"` checks. Each entry comes from a plugin manifest:

```json
{
  "scheme": "gdrive",
  "file": "gdrive://{space}/file/{id}",
  "folder": "gdrive://{space}/folder/{id}",
  "roots": ["gdrive://{space}/root", "gdrive://{space}/drive/{id}", "gdrive://{space}/shared-with-me"],
  "history_key": "gdrive:{id}"
}
```

- **[H-7] `roots`** lists the other addresses that can be library folders. The first draft had only `file` and `folder`, which would have rejected `gdrive://…/root`, `…/drive/…` and `…/shared-with-me`. Those are in users' `config.toml` today, and §9.1 uses one. At most 8 entries; `{id}` is optional in them.

- `{space}` and `{id}` match `[A-Za-z0-9._~-]{1,256}`, ~~so a URI can't inject into a request path~~ **[H-8]** and are never `.` or `..`, which that pattern allows and which would change a request path. Drive's stricter IDs all match, so existing URIs keep their meaning. An ID with `.` or `~` is valid here and invalid for Drive; the Drive plugin rejects it.
- **Pure string work.** `history_key_for()` runs while mpvx loads its history, before any plugin starts, so it can't be a message.
- **Rules outlive the plugin.** They are stored in `plugins.json` at install and kept after removal. History, playlists and library folders therefore still resolve, and reappear if the plugin is reinstalled.
- `http`, `https`, `file`, `content` and mpv's own protocol names are reserved. A scheme belongs to the first plugin that claims it; a second one can't be enabled.
- **[H-9]** A scheme is `[a-z][a-z0-9-]{1,31}`. Reserved names are those above plus everything in mpv's `protocol-list` property. mpv refuses to register a name it already has, and that error disables the plugin's streams with a message.
- **[H-9]** `history_key` must start with `<scheme>:` and contain `{id}`. Otherwise one plugin could overwrite the watch history of another, or of local files.
- **[H-9]** The `gdrive` rule is also compiled in. History and `config.toml` are read correctly on the first start after the update, when `plugins.json` is damaged, and in builds without plugins.

---

## 4. Plugin Package

### 4.1 Layout

A plugin is a folder with `mpvx-plugin.json` at its root. It is mounted read-only at `/plugin`.

```
mpvx-plugin.json
main.py            or bin/mpvx-gdrive
README.md, LICENSE
```

### 4.2 Manifest

```json
{
  "manifest": 1,
  "id": "gdrive",
  "name": "Google Drive",
  "version": "1.0.0",
  "description": "Stream from Google Drive and save videos to it.",
  "author": "mpvx",
  "license": "GPL-3.0-or-later",
  "homepage": "https://github.com/quiet-visage/mpvx-plugin-gdrive",
  "protocol": 1,
  "run": { "runtime": "native", "entry": "bin/mpvx-gdrive" },
  "activation": ["scheme", "settings", "command"],
  "permissions": ["network", "secrets", "sign_in", "library.provide", "player.ytdl", "notifications"],
  "schemes": [
    {
      "scheme": "gdrive",
      "file": "gdrive://{space}/file/{id}",
      "folder": "gdrive://{space}/folder/{id}",
      "roots": ["gdrive://{space}/root", "gdrive://{space}/drive/{id}", "gdrive://{space}/shared-with-me"],
      "history_key": "gdrive:{id}"
    }
  ],
  "stream_hosts": ["www.googleapis.com", "*.googleusercontent.com"],
  "auth_hosts": ["accounts.google.com"],
  "links": ["https://drive.google.com/*"],
  "settings": [
    { "key": "save_subtitles", "kind": "toggle", "label": "Save subtitles", "group": "Saving", "default": true }
  ],
  "commands": [
    { "id": "save-current", "label": "Save to Drive", "contexts": ["player"] }
  ]
}
```

| Field | Rules |
| :--- | :--- |
| `id` | `[a-z][a-z0-9-]{1,31}`. Unique, never changes. IDs starting with `mpvx` are reserved. |
| `version` | Semantic version. **[H-10]** Compared by the precedence rules of [SemVer 2.0](https://semver.org/): `1.0.0-beta` is older than `1.0.0`, and `+build` is ignored. |
| `protocol` | Protocol major version the plugin was written for (§5.4). |
| `run.runtime` | `native` or `python3`. Python runs as `/usr/bin/python3 -E -s <entry>`, so a plugin can import its own files; an optional `min_version` is checked first. Packages must be included in the plugin's folder. |
| `run.entry` | Relative path inside the folder. No `..`, no symlinks. |
| `activation` | When to start it (§6.2). |
| `permissions` | §7.2. Anything not listed is refused. |
| `stream_hosts`, `auth_hosts` | Host names mpvx may contact, or open in a browser, for this plugin. No IP addresses or `localhost`. A wildcard is allowed only as the first label, with at least two labels after it. **[H-10]** Names are lowercase ASCII (`xn--` for others) without a port or trailing dot. `*.example.com` matches `a.example.com` and `a.b.example.com`, but not `example.com`. |
| **[H-10]** `name`, `author`, `license` | 1–64 characters. `description`: at most 300. No control characters. |
| **[H-10]** `homepage`, `links` | `https` only. `*` is allowed only at the end of a `links` entry. |
| **[H-10]** `commands[].id` | `[a-z][a-z0-9-]{0,23}`, unique within the plugin. |
| **[H-10]** Counts | At most 4 schemes, 32 entries in each host or link list, 64 settings, 64 commands. |

- Unknown fields are ignored, so newer manifests load in older versions of mpvx. An unknown **permission** or **runtime** blocks the plugin, because ignoring it would be unsafe. **[H-10]** So do a missing `id`, `name`, `version`, `protocol` or `run`, a field of the wrong type, a duplicate ID, and `library.provide` without a scheme (or the reverse). The message names the field.
- The file is limited to 256 KiB and is parsed with the same fuzzed rules as other untrusted JSON (§19.4).

---

## 5. Protocol

### 5.1 Framing

- UTF-8, one JSON object per line, ending in `\n`. stdin carries messages to the plugin, stdout from it.
- **stderr is the log.** mpvx keeps the last 500 lines per plugin and shows them in Settings (§12.1).
- **Stray output.** A stdout line that doesn't start with `{` is treated as log output, so a leftover `print()` does no harm.
- **Broken messages.** A line that starts with `{` but isn't a valid message is answered with `-32700` or `-32600`. The tenth within a minute stops the plugin.
- **Size limit.** 4 MiB per line in both directions. A longer line stops the plugin.
- No batch arrays. **[H-11]** A line that starts with `[` is therefore log output, like any other line that doesn't start with `{`.
- **[H-11] Exactly one object per line.** Anything after it except spaces, tabs and `\r` makes the line invalid. A line that is empty or only spaces is ignored. Leading spaces are allowed. A byte-order mark is not, so such a line is log output.
- **[H-11] End of file:** a last line without `\n` is processed. mpvx then waits 1 s for the process to exit and treats the end as an exit (§6.3).
- **[H-11] Invalid text:** invalid UTF-8, or a `\u0000` in a string that mpvx reads, makes the message invalid (`-32700` and `-32602`). In a log line, invalid bytes become `U+FFFD`.
- **[H-11] Error replies to unreadable messages** have `"id": null`, as JSON-RPC requires. If the ID could be read, the reply uses it.

### 5.2 Messages

JSON-RPC 2.0. A message with an `id` is a request and gets exactly one reply; without one, it is a notification.

```json
{"jsonrpc":"2.0","id":4,"method":"source.open","params":{"uri":"gdrive://123/file/abc"}}
{"jsonrpc":"2.0","id":4,"result":{"name":"Movie.mkv","size":1400000000,"http":{"url":"https://www.googleapis.com/drive/v3/files/abc?alt=media","headers":{"Authorization":"Bearer x"}}}}
```

- Both sides can send requests. Each side numbers its own, so the same `id` can be in use in both directions.
- **[H-12] IDs** are integers from 0 to 2⁵³ − 1, or strings of 1 to 64 bytes. `null`, fractions and other types get `-32600`. mpvx uses integers from 1. An ID that is still unanswered can't be reused: `-32600`, and the first request continues.
- **[H-12] `params`** is an object or absent. `null` gets `-32600`, because JSON-RPC allows only structured values. An array gets `-32602`, because parameters are named.
- **[H-12] A reply** has exactly one of `result` and `error`. `"result": null` is a success. A reply with both or neither, or with an unknown ID, is ignored and logged. So is one that arrives after its deadline.
- **[H-12]** A plugin can have 64 requests unanswered. The 65th gets `not_now`.
- Replies can arrive in any order. mpvx processes each plugin's messages in the order it sent them.
- A plugin may send any of its requests as a notification when it doesn't need the result, except `library.page`, whose reply controls the pace (§9.2).
- **Cancelling:** the notification `cancel` with `{"id": 4}`. The reply is still required, usually error `-32003`.
- Unknown fields are ignored by both sides. An unknown method gets `-32601`.

### 5.3 Errors

| Code | Name | Meaning |
| :--- | :--- | :--- |
| `-32700`, `-32600`, `-32601`, `-32602`, `-32603` | (standard) | Parse error, invalid request, unknown method, bad parameters, internal error |
| `-32001` | `permission_denied` | The plugin lacks the permission. `data.permission` names it. |
| `-32002` | `not_found` | No such item, file or key |
| `-32003` | `cancelled` | |
| `-32004` | `not_now` | Not possible in this state, for example a dialog without a user action (§10.4) |
| `-32005` | `stale` | `load` names a file that is no longer open |
| `-32006` | `unavailable` | Offline, needs sign-in, or the plugin stopped |

A plugin can add `data.user_message` (plain text, up to 300 characters; **[H-13]** longer text is cut at 300 and ends in `…`). mpvx shows it together with the plugin's name. It can also add `data.action` (`{"label", "command", "args"}`), which becomes a button, for example *Play anyway*.

### 5.4 Handshake and Versions

```json
{"jsonrpc":"2.0","id":1,"method":"initialize","params":{
  "protocol":1,
  "host":{"name":"mpvx","version":"0.2.0","platform":"linux"},
  "instance":"f3a9c1d2",
  "paths":{"state":"/state","cache":"/cache","run":"/run/mpvx-plugin"},
  "permissions":["player.observe","player.control"],
  "settings":{}}}
{"jsonrpc":"2.0","id":1,"result":{"protocol":1,"subscribe":["player.chapter"]}}
```

- Nothing else is sent until the plugin replies. **[H-14]** Requests the plugin sends before that get `not_now`, and its notifications are ignored.
- **[H-14]** `params.protocol` is the manifest's `protocol`. If the reply has another number, or mpvx doesn't support the manifest's, the plugin goes to `Blocked` ("needs a different version of mpvx").
- **[H-14] `subscribe`** is optional. Unknown events, and events the plugin lacks the permission for, are skipped with a line in the log. They aren't an error, so a plugin for a newer mpvx still starts.
- After the reply, mpvx sends the **current** value of each subscribed event, so a plugin that starts mid-video isn't missing anything. **[H-14]** Events without a current value aren't sent: `player.chapter` when no file is open, when it has no chapters, or before its first chapter; `player.clock` and `player.tracks` when no file is open; `player.ended` and `library.changed` always. The example (§15) would crash otherwise.
- `protocol` changes only when something is removed or changes meaning. New methods, fields and events don't change it. mpvx supports the current and the previous major version.

### 5.5 Deadlines and Flow Control

| Request to the plugin | Deadline |
| :--- | :--- |
| `initialize` | 5 s |
| `source.open`, `source.renew`, `source.resolve_link`, `source.browse`, `source.create_folder` | 10 s |
| `source.thumbnail`, `source.sidecars` | 5 s |
| `library.sync` (the acknowledgement; pages follow) | 5 s |
| `command.run` | None. The user can cancel. |
| `ping` | 10 s |
| `shutdown` | 2 s |

- **[H-15] What the deadlines cover.** They run from the moment mpvx wants the answer, and include starting the plugin. A request made while the plugin is `Starting` or in `Backoff` waits for `Ready` within its own deadline. In `Blocked`, `Failed` or while turned off, it fails at once with `unavailable`. After a deadline, mpvx sends `cancel` and fails the request with `unavailable`.
- **A slow plugin.** mpvx queues at most 1 MiB per plugin. **[H-15]** Replies to `player.read` aren't counted: one is 1.33 MiB, so a single read would have filled the queue, and a plugin that computes between reads would have been killed as hung. They are limited by their own rule (§10.6). A single larger message is allowed when the queue is empty. Unsent state events are replaced by newer ones of the same kind. If the queue stays full for 5 s, the plugin is treated as hung (§6.3).
- **A noisy plugin.** mpvx handles 500 messages per second per plugin, with bursts up to 2 000. Beyond that it stops reading, and the pipe makes the plugin wait. Nothing is dropped.
- **Health.** A plugin that lists `ping` in `subscribe` gets one after 30 s without sending anything. It is optional so that small scripts needn't handle it. Other plugins are watched through their exit, their deadlines and their queue.

### 5.6 Methods

**[H-16]** The tables below name the methods. The exact members of every request, reply and event are the structs in §27.5, whose member names are the JSON names. Limits and errors are in §26.

`→` is mpvx to plugin, `←` is plugin to mpvx. Every method needs the listed permission (§7.2).

**Lifecycle (no permission)**

| | Method | Purpose |
| :--- | :--- | :--- |
| → | `initialize`, `ping`, `shutdown` | §5.4, §5.5, §6.4 |
| ↔ | `cancel` | §5.2 |
| → | `settings.changed {values}` | The user changed this plugin's settings |
| → | `command.run {command, args, context}` | A menu item, shortcut, button or job action. `context` says where it came from, and names the item or file. The reply can be empty, or `{"open_url": …}` to open a page whose host matches `links` or `auth_hosts`. |
| ← | `plugin.set_autostart {enabled}` | Start with mpvx next time, for example because transfers are unfinished |

**Player events: `player.observe`** (sent only if subscribed)

| | Event | Content |
| :--- | :--- | :--- |
| → | `player.file` | `{load, title, duration, remote}`, plus `uri` with the `player.paths` permission. ~~`null` when nothing is open.~~ **[H-16]** `{"load": null}` when nothing is open, because JSON-RPC doesn't allow `params` to be `null`. `duration` is `null` for live streams. |
| → | `player.clock` | `{load, position, speed, paused, buffering, at_ms}` |
| → | `player.chapter` | `{load, index, title, start, end}`. `end` is `null` if unknown. |
| → | `player.tracks`, `player.volume`, `player.ended` | |

- **`load`** numbers each opened file, from 1. A command that carries an old `load` fails with `stale`, so a late seek can't affect the next video.
- **`player.clock` isn't a tick.** It is sent when playback starts, pauses, seeks, buffers or changes speed, and every 10 s. In between, the position is ~~`position + speed × (now − at_ms)`~~ **[H-16]** `position` while `paused` or `buffering`, and otherwise `position + speed × (now − at_ms) / 1000`. `position` is in seconds and `at_ms` in milliseconds. `at_ms` is `CLOCK_MONOTONIC`, which the sandbox shares.

**Player control: `player.control`**

| | Method |
| :--- | :--- |
| ← | `player.play`, `player.pause`, `player.stop`, `player.next`, `player.previous` |
| ← | `player.seek {to \| by, load?, exact?}` |
| ← | `player.set_volume`, `player.set_mute`, `player.set_speed`, `player.set_track {kind, id}` |
| ← | **[I-91]** `player.set_loop {mode}` with `off`, `video` or `queue`; `player.set_fullscreen {fullscreen}` |
| ← | `player.status` → everything above in one reply, and **[I-91]** the `loop` mode. Needs only `player.observe`. |
| ← | **[I-86]** `player.chapters {load?}` → all chapters. Needs only `player.observe`. |
| ← | `player.open {item}`. With `player.open_uri`, also `{uri}`. |
| ← | `player.ytdl` → yt-dlp's data for the current video. Needs `player.ytdl`. |

**The playing video:** each method has its own permission — §10.6 and §10.7

| | Method | Permission |
| :--- | :--- | :--- |
| ← | `player.read {load, offset, length}` → `{data, size}` | `player.read_file` |
| ← | `player.add_subtitles {load, title, language?, format, text, select?}` | `player.add_subtitles` |

**Library and queue: `library.read`**

| | Method |
| :--- | :--- |
| ← | `library.search {query, cursor?, limit}`, `library.list {folder?, cursor?, limit}`, `library.continue_watching {cursor?, limit}` |
| ← | `queue.get`; with `player.control`, also `queue.add {item, next?}`, `queue.remove`, `queue.clear`, **[I-86]** `queue.play {index, item}` |
| ← | **[I-87]** `playlists.list`, `playlists.get {playlist, cursor?, limit}`; with `player.control`, also `playlists.play {playlist, index?, item?}` |
| ← | **[I-89]** With `playlists.write`: `playlists.create {name, items?}`, `playlists.add {playlist, items}`, `playlists.remove {playlist, index, item}`, `playlists.move {playlist, index, item, to}`, `playlists.rename {playlist, name}`, `playlists.delete {playlist}`, `playlists.restore {playlist}` |
| ← | **[I-90]** With `history.write`: `library.set_watched {items, watched}` |
| → | `library.changed` (event) |

Items carry an opaque `item` ID: a hash of the history key with a random per-installation salt. It doesn't reveal the path, and it stays the same between sessions.

**Providing a source: `library.provide`** — §8 and §9

| | Method |
| :--- | :--- |
| ← | `source.roots {roots}` |
| → | `library.folders {folders}`, a notification **[I-36]** |
| → | `library.sync {space, cursor}` |
| ← | `library.page {space, reset?, upsert, remove, cursor?, done}` |
| → | `source.open`, `source.renew`, `source.thumbnail`, `source.sidecars`, `source.resolve_link`, `source.browse`, `source.create_folder` |

**Host services** — §10

| | Method | Permission |
| :--- | :--- | :--- |
| ← | `secrets.get`, `secrets.set`, `secrets.delete`, `secrets.list` | `secrets` |
| ← | `auth.begin`, `auth.open` | `sign_in` |
| ← | `ui.page`, `ui.toast`, `ui.confirm`, `ui.form`, `ui.pick_file`, `ui.pick_folder` | none (limits in §10.4) |
| ← | `ui.notify` | `notifications` |
| ← | `jobs.update`, `jobs.remove` | none |

---

## 6. Supervisor

### 6.1 States

```mermaid
stateDiagram-v2
    [*] --> Stopped
    Stopped --> Blocked: no sandbox, missing runtime,\nor not approved
    Blocked --> Stopped: resolved
    Stopped --> Starting: activation
    Starting --> Ready: initialize reply
    Starting --> Backoff: exit, or 5 s without a reply
    Ready --> Backoff: exit, hang, or protocol fault
    Backoff --> Starting: delay over
    Backoff --> Failed: 5th failure in 5 min
    Failed --> Starting: Restart, or a new version
    Ready --> Stopping: disabled, updated, or mpvx quits
    Stopping --> Stopped
```

**[H-17] Every state and event.** The diagram shows the usual paths; this table is complete. "Off" is `Stopped` with the switch turned off. "Again" means that the plugin starts again after `Stopped`.

| Event | Off | Stopped | Blocked | Starting | Ready | Backoff | Failed | Stopping |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| Activation (§6.2) | ignored | `Starting`, or `Blocked` if a check fails | checked again: `Starting` or `Blocked` | – | – | – (the delay isn't shortened) | ignored | again, unless turned off or quitting |
| `initialize` reply | – | – | – | `Ready` | logged | – | – | logged |
| Exit, hang, 5 s without a reply, protocol fault | – | – | – | `Backoff` or `Failed` | `Backoff` or `Failed` | – | – | `Stopped` |
| Delay over | – | – | – | – | – | `Starting` | – | – |
| Turned off | – | Off | Off | `Stopping`, then Off | `Stopping`, then Off | Off, delay cancelled | Off, failures forgotten | Off; "again" is dropped |
| Turned on | `Stopped`; activation is checked | – | – | – | – | – | – | – |
| Restart | ignored | `Starting` | checked again | `Stopping`, again | `Stopping`, again | `Starting`, failures forgotten | `Starting`, failures forgotten | again |
| New version, or a grant changed (§7.3) | – | – | checked again | `Stopping`, again | `Stopping`, again | `Starting`, failures forgotten | `Starting`, failures forgotten | again |
| Revoked, or approval missing | – | `Blocked` | `Blocked` | `Stopping`, then `Blocked` | `Stopping`, then `Blocked` | `Blocked` | `Blocked` | then `Blocked` |
| mpvx quits | – | – | `Stopped` | `Stopping` | `Stopping` | `Stopped` | `Stopped` (still saved as failed) | – |

"–" means nothing changes. Any exit mpvx didn't ask for is a failure, also with exit code 0.

### 6.2 Activation

| Value | Starts the plugin when |
| :--- | :--- |
| `startup` | mpvx starts |
| `player` | The first file opens |
| `scheme` | A library folder, history entry or playback needs one of its schemes |
| `command` | One of its commands or links is used |
| `settings` | Its settings page is opened |

- Drive uses `scheme`, `settings` and `command`. **Someone who has never connected Drive never has a Drive process running.**
- `plugin.set_autostart` adds `startup` until it is cleared.
- A started plugin runs until mpvx quits, or until it is disabled or updated.
- Enabled plugins start after the first frame is drawn, so they don't slow down startup.

### 6.3 Failure Handling

- **Exit** is detected through a pidfd in T9's `epoll`.
- **Hang** means no reply to a `ping` the plugin asked for (§5.5), three missed deadlines in a row, or a queue that stays full for 5 s. The plugin is killed and handled like a crash.
- **Backoff:** ~~1, 2, 4, 8 … up to 60 s~~ **[H-18]** 1, 2, 4, then 8 s; back to 1 s after 60 s in `Ready`. Longer delays can't happen: a plugin that never stays up for 60 s reaches its fifth failure within the 5 minutes below, in at most 275 s.
- **Giving up:** five failures within 5 minutes lead to `Failed`, which is saved **[H-18]** for that version of the plugin. The fifth one counts if it comes exactly 5 minutes after the first. A notice names the plugin and offers **Restart** and **Show log**.
- **What a crash does:**
  - Pending requests to the plugin fail with `unavailable`.
  - Open streams keep playing with the headers they have (§8.3).
  - The library stays browsable from the mirror (§9).
  - Its jobs are shown as interrupted until it reports again.
  - Open dialogs belonging to it close.
- After a restart the plugin gets a fresh `initialize`. mpvx keeps no other per-process state for it.

### 6.4 Stopping

1. Send `shutdown` and wait up to 2 s for the reply. **[H-19]** Skipped if the plugin hasn't answered `initialize` yet, since nothing may be sent before that.
2. Close stdin and wait up to 1 s for the exit.
3. `SIGKILL` the `bwrap` process, which ends everything inside (§2.2).

There is no `SIGTERM` step, because it would kill a sandboxed plugin without warning (§2.2). Plugins stop in parallel, so quitting mpvx is delayed by at most 3 s in total, after the window has closed. If mpvx itself is killed, `--die-with-parent` ends the plugins, so a plugin must save anything important as it happens rather than at shutdown.

**Without isolation** (§7.4) there is no `bwrap` to clean up. The plugin runs in its own process group, and step 3 kills that group. Two guarantees are weaker: a child that has left the group can survive, and if mpvx is killed, the plugin notices only because its stdin closes.

---

## 7. Sandbox & Permissions

### 7.1 Command Line

```
mpvx-plugin-launch <pid of mpvx> \
bwrap --unshare-all --die-with-parent --new-session --clearenv
      --setenv PATH /usr/bin --setenv LANG C.UTF-8
      --setenv XDG_RUNTIME_DIR /run/mpvx-plugin/<instance>
      --setenv HOME /state --setenv XDG_CACHE_HOME /cache
      --ro-bind /usr /usr  --symlink usr/lib64 /lib64  --symlink usr/lib /lib  --symlink usr/bin /bin
      --proc /proc --dev /dev --tmpfs /tmp
      --ro-bind-try /etc/localtime /etc/localtime
      --ro-bind-try /etc/ld.so.cache /etc/ld.so.cache  --ro-bind-try /etc/alternatives /etc/alternatives
      --ro-bind <plugin folder> /plugin
      --bind <state>/plugins/<id> /state
      --bind <cache>/plugins/<id>/data /cache
      --bind $XDG_RUNTIME_DIR/mpvx/<id> /run/mpvx-plugin
      --chdir /plugin
      -- <entry>
```

With the `network` permission, add `--share-net` and read-only binds of `/etc/ssl`, `/etc/pki`, `/etc/ca-certificates`, `/etc/crypto-policies`, `/etc/nsswitch.conf`, `/etc/hosts` and `/etc/resolv.conf`, for those that exist.

- **`resolv.conf` is often a symlink out of `/etc`.** If so, its real parent folder is bound and the link recreated, because the file is replaced when the network changes and a bound file would go stale (P0-V5).
- **`/lib`, `/lib64`, `/bin`:** on systems where these are real folders, they are bound instead of linked.
- **`mpvx-plugin-launch`** is a very small program that sets Landlock's abstract-socket scope and then runs `bwrap`, which can't do this itself. Landlock restrictions are inherited, so they cover the plugin and everything it starts. It needs Linux 6.12; on older kernels it runs `bwrap` without the scope (§7.5).
  - **[H-20]** Before that, in this order: it sets its own parent-death signal to `SIGKILL`; it exits with code 125 if its parent isn't `<pid of mpvx>`; it closes every descriptor above 2 (§2.2). If `bwrap` can't be run, it exits with 127.
  - **[H-20]** Support is asked of the kernel (`landlock_create_ruleset` with `LANDLOCK_CREATE_RULESET_VERSION` returning 6 or more), not read from the kernel version. Landlock can be compiled out (`ENOSYS`) or turned off at boot (`EOPNOTSUPP`) on a new kernel. If the kernel offers the scope and setting it fails, the plugin doesn't start.
- **[H-20] `HOME` and `XDG_CACHE_HOME`.** There is no `/etc/passwd`, so without `HOME` Python's `Path.home()` raises an error and `~` isn't expanded (probe).
- **[H-20] `$XDG_RUNTIME_DIR` missing on the host:** mpvx uses `$XDG_CACHE_HOME/mpvx/run/<id>/` instead. Folders are created with mode `0700`.
- **[H-20] Left-over window folders:** mpvx holds a lock for each `<instance>` it creates, kept outside the folders plugins can see. At the start of a plugin it deletes the instance folders nobody holds a lock for.
- **[H-20] Nothing is mounted below a folder a plugin can write to.** In bubblewrap before 0.12.0, a symlink planted there let the setup write outside the sandbox (CVE-2026-87766). §7.3 refuses nested grants for this reason.
- **[H-46] Older versions of `bwrap` are allowed.** According to the advisory, the problem exists only while `bwrap` creates files or folders inside content an attacker controls, before the plugin runs. The command above never does that: every mount point is created in the sandbox's own empty root. This must stay true, so a test checks it for every command line (§28.1). If `bwrap --version` is below 0.12.0, Settings shows: "Your version of bubblewrap has a known security problem. mpvx doesn't use the affected feature, but you should update it." The note can also appear where a distribution has fixed an older version.
- **`/etc/ld.so.cache` and `/etc/alternatives`** let programs in `/usr/bin`, such as `ffmpeg`, start normally. They contain no personal data.
- **`/cache` is only the `data` subfolder.** The library mirror and subtitle files next to it (§11.5) stay hidden, so a plugin can't change them behind mpvx's back.
- **`XDG_RUNTIME_DIR`** points to a folder made for this mpvx window, so plugins of two windows don't mix. It holds only sockets the plugin makes there, such as the MCP plugin's (§14). ~~It holds only what mpvx puts there, such as the Discord relay.~~ **[H-47]**
- `--new-session` stops the plugin from typing into the terminal mpvx was started from.

### 7.2 Permissions

The consent dialog shows the text in the last column.

| Permission | Allows | Shown to the user |
| :--- | :--- | :--- |
| `player.observe` | Player events, `player.status` | See what's playing |
| `player.paths` | File paths and addresses in those events | See where your files are stored |
| `player.control` | Playback commands, queue changes | Control playback |
| `player.open_uri` | Opening any path or URL | Open any file or address |
| `player.ytdl` | yt-dlp's data for the current video | See the source address of online videos |
| `player.read_file` | `player.read` (§10.6) | **Read the contents of the video that's playing** |
| `player.add_subtitles` | `player.add_subtitles` (§10.7) | Add subtitles to videos |
| ~~`discord`~~ | ~~The Discord relay (§10.8)~~ | ~~Talk to the Discord app on this computer~~ **[H-47]** Removed |
| `library.read` | Search, lists, Continue Watching, **[I-87]** playlists | See your library, playlists and watch history |
| **[I-89]** `playlists.write` | Changing playlists; needs `library.read` too | Create, change and delete your playlists |
| **[I-90]** `history.write` | `library.set_watched`; needs `library.read` too | Mark your videos as watched or not watched |
| `library.provide` | Its own library folders and streams | Add its own videos to your library, loaded from *host names* **[H-21]** |
| `network` | Outgoing and local connections, including `127.0.0.1` | **Use the internet, your local network and services on this computer** |
| `secrets` | Its own entries in the keyring | Store passwords for itself |
| `sign_in` | Opening `auth_hosts` in the browser | Open a sign-in page (*host names*) |
| `notifications` | Desktop notifications | Show notifications |
| **[H-50]** `browser_cookies` | `cookies.get` (§10.9). Only plugins that ship with mpvx can have it; in any other manifest it makes the plugin `Blocked`. | Use your browser's sign-in for a site, after asking you |

- **`network` is all or nothing.** bubblewrap can't limit which servers a plugin contacts, so the text must not suggest otherwise. `stream_hosts` limits only what **mpvx** fetches for the plugin (§8.2).
- **[H-21] A plugin without `network` can still send data out** in the addresses it asks mpvx to fetch or open: `stream_hosts`, `auth_hosts` and `links`. That is why the dialog names the hosts, and why an update that adds a host needs approval like one that adds a permission.
- Permissions are checked in `PluginHost` before a method runs. Approval is stored per permission set, so an update that asks for more needs approval again (§11.4).

### 7.3 Access to User-Chosen Paths

A plugin can't ask for "the home folder". Instead, a setting of kind `folder` or `executable` is itself the grant: choosing a path in Settings makes that path visible inside the sandbox, at the same location.

| Kind | Access |
| :--- | :--- |
| `folder` | Read and write |
| `executable` | Read only; the file itself, with symlinks resolved |

**[H-22] Which paths can be chosen.** The setting is refused, with the reason, if the path isn't absolute, doesn't exist, has the wrong type, or:
- is `/` or the home folder, or contains the home folder;
- is in, or contains, mpvx's own config, state, data, cache or runtime folder. Otherwise a plugin could write its own approvals into `plugins.json`;
- is in, or contains, a path the sandbox uses itself: `/usr`, `/etc`, `/proc`, `/dev`, `/tmp`, `/run`, `/plugin`, `/state`, `/cache`, `/bin`, `/lib`, `/lib64`. An `executable` in `/usr` is accepted and needs no mount;
- is in, or contains, another path this plugin was granted.

The checks use the path with all symlinks resolved, and run again at every start, because `config.toml` can be edited by hand. If a path has disappeared, the plugin starts without it and the setting is sent as `""`; `bwrap` would otherwise refuse to start and the plugin would end up in `Failed`.

**[H-22] The manifest can't set a `default` for these two kinds.** It would be a grant the user never made.

Mounts are fixed when a process starts, so changing such a setting restarts the plugin. Programs in `/usr/bin` are always visible, which covers `yt-dlp` and `ffmpeg` installed from distribution packages.

### 7.4 When Isolation Isn't Available

Before the first plugin starts, mpvx runs `bwrap … /usr/bin/true` once per launch. **[H-23]** The check uses `mpvx-plugin-launch` and the full §7.1 command line, once without and once with `--share-net`, because AppArmor and Landlock problems only show with the real options. It has 5 s; taking longer counts as a failure. The text `bwrap` prints becomes the reason shown. If it is missing or fails (some distributions restrict unprivileged user namespaces, P0-V2):

**[H-23]** Ubuntu is the known case. Since 24.04 it restricts these namespaces through AppArmor. ~~Its 26.04 package includes a profile for `/usr/bin/bwrap` that appears to allow what §7.1 needs, while programs *inside* get no capabilities, so a plugin that starts its own sandbox fails there. Neither is confirmed by a test (P0-V2).~~

**[H-48]** The packages show how it works:

- A program needs an AppArmor profile that allows `userns`. Flatpak has one, and passes it on to the `bwrap` it starts. Firefox, Chrome, Steam and others have one too.
- **24.04:** the profile for `bwrap` itself is only an example and isn't active. So `bwrap` started by mpvx is expected to fail.
- **26.04:** the profile for `/usr/bin/bwrap` is active. Programs inside get no capabilities, so a plugin that starts its own sandbox fails there.
- mpvx therefore ships a profile for `mpvx-plugin-launch` (§16). This is read from the packages and hasn't been run on Ubuntu (P0-V2).
- **If the check fails** while `/proc/sys/kernel/apparmor_restrict_unprivileged_userns` is `1` and `/etc/apparmor.d/mpvx-plugin-launch` doesn't exist, the reason shown is "This system needs a one-time permission before mpvx can isolate plugins", with the two commands from §16 and a **Copy** button. mpvx never runs them itself.

Whenever `bwrap` is missing or the check fails:

- The plugin goes to `Blocked`. **It doesn't run.**
- Its page says: "mpvx can't isolate plugins on this system, so *Google Drive* wasn't started." It gives the reason and, where known, the fix ("Install bubblewrap").
- **Run without isolation…** is offered as described below.
- ~~**This includes the bundled Drive plugin** (open question 1).~~
- **No longer (I-83):** ~~**[H-49] Exception: plugins that ship with mpvx.**~~ Google Drive ran without isolation instead of being `Blocked`. The same code runs inside mpvx without a sandbox today, so nothing gets less safe, and an update doesn't stop Drive.
  - It applies to the IDs compiled into mpvx (now only `gdrive`), for the bundled version and for versions from the signed index. It never applies to unlisted or development plugins, or where the isolation check passes.
  - The plugin's page and its row show "Not isolated on this system", with the reason and the fix. No dialog appears, and nothing is saved, so Drive is isolated again as soon as the check passes.

**Running without isolation.** Some plugins can't work in the sandbox at all (§7.6). Who may run without it:

| Plugin | Isolation works here | Isolation isn't available |
| :--- | :--- | :--- |
| Bundled, or from the index | **Always isolated.** No option is shown. | Blocked, with an override |
| Unlisted, or `--plugin-dev` | Isolated by default, with an override | Blocked, with an override |

- The override is in the plugin's **Permissions** section. It asks for confirmation with a danger button: "*Name* will be able to read and change all your files, like any other program you run."
- It applies to one plugin and is stored in `plugins.json`, not in `config.toml`, so it doesn't spread to other machines with synced settings.
- The plugin's page and its row in the list then show "Not isolated".
- An update from an unlisted repository resets it, because the new code hasn't been approved to run that way.
- If an unlisted plugin is later installed from the index, the override is dropped.
- The plugin gets real paths in `initialize`, and starts with the same reduced environment plus `HOME` and the desktop session's variables.
- Permissions still decide which mpvx methods it may call, but they no longer limit what else it can do. The confirmation says so.

### 7.5 What the Sandbox Doesn't Protect Against

- A plugin with `network` can send anything it is allowed to read anywhere: library titles with `library.read`, the video itself with `player.read_file`. The permissions dialog says so when both are requested. Consent is the only control.
- With `network`, a plugin can reach services on this computer that listen on `127.0.0.1`. Many of these have no password.
- **On kernels older than 6.12,** **[H-20]** or with Landlock turned off, a plugin with `network` can also reach abstract Unix sockets. If the X server listens on one and accepts the connection, the plugin could watch the keyboard and screen. Settings shows a note on such systems. Without `network`, these sockets are never reachable.
- There is no system-call filter in v1, so a kernel vulnerability could still be exploited.
- There are no CPU or memory limits in v1. **[H-20]** `/tmp` is in memory, so a plugin that writes there uses RAM, up to half of it by default.

### 7.6 What Fits in the Sandbox

| Plugin | Works? | Needs |
| :--- | :--- | :--- |
| Chapter skipper, sleep timer | ✅ | `player.observe`, `player.control` |
| MCP | ✅ | Also `library.read`; no network |
| Scrobbler, webhook | ✅ | `player.observe`, `network` |
| ~~Discord Rich Presence~~ | ❌ | ~~`player.observe`, `discord`; no network~~ **[H-47]** Not supported |
| Subtitle downloader | ✅ | `player.read_file` (to identify the file), `player.add_subtitles`, `network` |
| Speech-to-text subtitles on the CPU | ✅ | `player.read_file`, `player.add_subtitles` |
| Drive, or another service with fixed HTTPS hosts | ✅ | `library.provide`, `network` |
| Jellyfin or WebDAV on the user's own server | ❌ in v1 | Server addresses entered by the user (§22) |
| Anything that uses the GPU | ❌ in v1 | §22 |
| Own windows, overlays or audio | ❌ | Only without isolation (§7.4) |

---

## 8. Remote Streams

### 8.1 Opening

`RemoteStream` is today's `DriveStream` without its Google-specific code. It keeps the windowing, prefetch, integrity check and cancellation of [Google Drive Spec §5.3–5.5](https://github.com/quiet-visage/mpvx-plugin-gdrive/blob/main/docs/google-drive-spec.md).

1. mpvx registers each scheme on every mpv handle, as `register_gdrive` does now.
2. mpv opens a URI. On mpv's thread, mpvx starts the plugin if needed and sends `source.open {uri}`.
3. The plugin replies:

```json
{
  "name": "Movie.mkv",
  "size": 1400000000,
  "http": {
    "url": "https://www.googleapis.com/drive/v3/files/abc?alt=media&supportsAllDrives=true",
    "headers": { "Authorization": "Bearer x" },
    "expires_in_s": 3300
  }
}
```

4. mpvx fetches byte ranges itself. `name` becomes the title, **[H-24]** on the player's handle only, as today.

**[H-24]** Opening fails, and the message is shown, if `size` is missing or `0`, if `http` is missing or breaks a rule in §8.2, or if `uri` isn't a `file` address of the plugin's own scheme (this last check is made before the plugin is asked). A request to open the same address again asks the plugin again; nothing is cached. If the user picks another file while one is opening, mpvx drops the answer; mpv itself can move on only when `open` returns, so at most after the 10 s deadline.

mpv never sees the URL or the headers, as today. The connection costs one extra message per open.

### 8.2 Rules for `http`

- The URL must be `https`, and its host must be in `stream_hosts`. Redirects are followed only to hosts in that list, and ~~`Authorization` isn't~~ **[H-25] none of the plugin's headers are** forwarded to a different host. libcurl protects only `Authorization` and `Cookie`, so a key in `X-Api-Key` would leak. mpvx therefore follows redirects itself, at most 5, and checks each address. "Different" means another scheme, host or port.
- **[H-25] Also refused in a URL:** a port other than 443, a user name or password, an IP address, control characters, and more than 8 KiB.
- **[H-25] Header names** are HTTP tokens (letters, digits and `` !#$%&'*+-.^_`|~ ``). **Values** contain no line break, NUL or other control character except tab. libcurl sends them as they are, so a line break would add a header and get around the next rule. At most 32 headers and 16 KiB in total.
- mpvx sets `Range` itself. A plugin can't set `Range`, `Host`, `Content-Length` or `Connection`, **[H-25]** nor `Accept-Encoding`, `Transfer-Encoding`, `TE`, `Trailer`, `Upgrade`, `Expect` or any `Proxy-*` header. Upper and lower case don't matter. A reply that sets one is refused as a whole.
- `headers` are treated as secrets: never logged, written to disk, or passed to mpv.
- The same `http` object is used for thumbnails. **[H-25]** A thumbnail can be 8 MiB at most, and has 10 s.
- **[H-25] For tests only,** `HostOptions::allow_loopback_http` accepts `http://127.0.0.1:<port>`. No option, setting or environment variable turns it on in the app. Without it the generic range server of §19.1 couldn't be used at all.

These rules stop a plugin without the `network` permission from using mpvx to reach arbitrary servers.

### 8.3 Renewal and Errors

mpvx retries network failures and `5xx` itself. For other failures, and shortly before `expires_in_s` runs out, it asks the plugin:

```json
{"uri":"gdrive://123/file/abc","status":403,"body":"{\"error\":{\"errors\":[{\"reason\":\"downloadQuotaExceeded\"}]}}","attempt":1}
```

`body` is limited to 4 KiB, and `status` is `0` for an early renewal. The plugin answers `source.renew` with one of:

| Reply | Effect |
| :--- | :--- |
| `{"http": {…}}` | Continue from the same position |
| `{"retry_after_ms": 2000}` | Wait, then repeat the same request |
| An error with `user_message` and optionally `action` | Stop and show the message |

- At most 6 renewals in a row without receiving any bytes. **[H-26]** The 7th failure stops the stream. `attempt` counts from 1 and starts again once bytes arrive.
- **[H-26] One renewal at a time per stream.** The two parallel downloads of a stream share the answer.
- **[H-26]** The new `http` follows §8.2 like the first. `retry_after_ms` is limited to 0–30 000. The request includes `retry_after_s` when the server sent `Retry-After`, and mpvx never retries sooner than that, up to the same 30 s (I-81).
- **[H-26] What counts as a failure:** `416` is the end of the file. `200` for a range that doesn't start at 0, or a different total size than at opening, stops the stream ("The file changed"). `401`, `403`, `404`, `429` and other `4xx` go to the plugin.
- **[H-26] Early renewal** starts 60 s before the headers expire, or at half their lifetime if that is less than 120 s. The time is a hint: `CLOCK_MONOTONIC` stops during suspend, so after waking up the first request may get a `401`, which goes to the plugin as usual.
- **If the plugin is down,** the stream continues until its headers stop working. It then waits for the restarted plugin within the existing 30 s retry budget.
- The table in [Google Drive Spec §5.6](https://github.com/quiet-visage/mpvx-plugin-gdrive/blob/main/docs/google-drive-spec.md) keeps its behaviour: the Drive plugin decides what each `403` means, and *Play anyway* becomes an `action`.

### 8.4 Sources Without a URL (v2)

Some sources can't be expressed as an HTTPS range request (SFTP, torrents, encrypted storage). For these, v2 can add a per-stream Unix socket carrying raw bytes. The `source.open` reply leaves room for it: `http` is one of several possible fields.

---

## 9. Library Mirror

### 9.1 Model

`RemoteIndex` is the storage half of today's `DriveIndex`. It holds one tree per **space**, a plugin-chosen name; for Drive, an account ID.

`source.roots` tells mpvx which library folders exist:

```json
{"roots":[{"uri":"gdrive://123/root","space":"123","folder":"0ABC","name":"My Drive","detail":"me@example.com","state":"ready"}]}
```

`state` is `ready`, `connecting`, `offline`, `needs_sign_in` or `missing`. An optional `message` and `action` fill the banner over the library, for example **Reconnect**.

**[H-27] How this relates to the user's list.** `library.roots` in `config.toml` stays the list of library folders, and the user owns it. `source.roots` describes folders and can suggest them:

- A root that is already in the list gets its name, detail and state from here.
- A root with `add: true` is added to the list if a `command.run` of this plugin is unanswered (the user just picked it), or if this address was never added for this plugin before. mpvx remembers the addresses in `plugins.json`, so a folder the user removed doesn't come back. This replaces today's `library_setup_done`.
- Each message replaces the descriptions from the last one. A root that is no longer mentioned keeps its place in the list and is shown as `missing`. A plugin that starts with an empty list therefore can't delete the user's folders.
- `forget: [uri, …]` removes folders from the list, for example when an account is removed. It works only during a `command.run`.
- The reply names what was `added` and what was `refused`, with the reason. The limit of 32 library folders stays.
- When no root or `forget` refers to a space any more, its mirror is deleted.

Each node in the tree:

| Field | Meaning |
| :--- | :--- |
| `id`, `parents`, `name`, `kind` | `kind` is `folder`, `video`, `subtitle` or `image`. Several parents are allowed. |
| `target` | For a shortcut: the node it points to. mpvx follows at most 8, as now. |
| `size`, `mtime_ms`, `tag` | `tag` changes when the content changes (Drive: the MD5) |
| `duration`, `width`, `height` | If known |
| `thumb` | True if `source.thumbnail` can return a preview |

A flat list, such as Drive's *Shared with me*, is a folder node the plugin makes up.

### 9.2 Syncing

1. mpvx sends `library.sync {space, cursor}` when a root is first needed, when the window regains focus (at most once a minute), and on **Refresh**. `cursor` is whatever the plugin last sent, or `null` for a full listing.
2. The plugin sends `library.page` **requests** with up to 1 000 changes each.
3. mpvx replies once a page is applied. The plugin keeps at most 2 pages unanswered, which stops a large library from flooding mpvx.
4. The last page has `done: true` and the new `cursor`.

- `reset: true` on the first page starts a full rebuild. The old tree stays visible until `done`, so folders don't disappear during a rebuild. On the very first sync, items appear page by page.
- The mirror and its cursor are saved together in `$XDG_CACHE_HOME/mpvx/plugins/<id>/mirror/`, outside the folder the plugin can see. If the file is lost or damaged, mpvx asks for a full listing.
- **Limits:** 500 000 nodes per plugin, 1 KiB per name. ~~Beyond that, `library.page` fails~~ **[H-28]** With more nodes, `library.page` fails with `-32602` and the root shows "This library is too large". A longer name is cut at a character boundary; one odd file name must not make a whole library unusable.
- **[H-28] A page is applied completely or not at all.** One invalid node (bad ID, unknown `kind`, more than 32 parents) rejects the page with `-32602`, naming the ID. More than 1 000 changes in a page are rejected too.
- **[H-28] Applying a page twice gives the same tree.** `upsert` replaces the node with that ID, `remove` of an unknown ID does nothing, and within a page `remove` is applied first. That is what makes it safe to repeat a sync from the saved cursor.
- **[H-28] Order and loops:** a node can arrive before its parent and is hidden until the parent exists. Removing a folder hides what is only reachable through it. A loop of parents is cut when walking the tree.
- **[H-28] One sync per space.** A second request while one is running does nothing. If no page arrives for 120 s, the sync is given up, its unfinished rebuild is dropped, and the root shows `offline`.
- **[H-28] Pages without a sync** are accepted for a space that has completed one, with `done: true` and neither `reset` nor `cursor`. The saved cursor doesn't change. Drive needs this to show a file right after uploading it, because Google's list of changes lags behind; mpvx does so today. Any other page without a sync gets `not_now`.

### 9.3 `RemoteSource`

One `LibrarySource` implementation serves all plugins. `list`, `walk`, `crumbs`, `visit_file` and `visit_history_key` read the mirror and send nothing.

| Feature | How |
| :--- | :--- |
| Thumbnails | `source.thumbnail {uri, max_dim}` → `{http}`; mpvx downloads. Then the existing cover and frame tiers, through `RemoteStream`. |
| Sidecar subtitles and covers | Found in the mirror. `source.sidecars` is asked only for files that aren't in it, such as an opened link. |
| Which account plays a history entry | A search across the mirrors of all spaces, preferring the root in view |

---

## 10. Host Services

### 10.1 Secrets

The existing `SecretStore` moves to `src/plugin/`. Entries are stored under the kind `plugin:<id>`, which mpvx sets itself, so a plugin can't name another plugin's entries. Limits: 64 entries, 16 KiB each. **[H-29]** Keys are `[A-Za-z0-9._-]{1,128}`. `secrets.get` of an unknown key gives `not_found`; `secrets.delete` of one succeeds. If the keyring is locked and the user doesn't unlock it within 2 minutes, the answer is `unavailable`, never `not_found`, so a plugin doesn't mistake it for being signed out. The file fallback and its warning stay as in [Google Drive Spec §4.6](https://github.com/quiet-visage/mpvx-plugin-gdrive/blob/main/docs/google-drive-spec.md). Removing a plugin offers to delete its entries.

### 10.2 Sign-In

The sandbox can't open a browser, so mpvx runs the redirect part of OAuth:

1. `auth.begin` → `{session, redirect_uri}`. mpvx listens on `127.0.0.1` with a random port. **[H-30]** Works only while a `command.run` is unanswered, like the prompts in §10.4; otherwise `not_now`. A plugin can't open browser tabs on its own.
2. The plugin builds the authorization URL, including its PKCE challenge and `state`.
3. `auth.open {session, url}`. mpvx checks that the host is in `auth_hosts`, opens the browser, and waits up to 5 minutes. The dialog shows the link with a Copy button, because a browser may not open (I-85). **[H-30]** The URL must be `https` and contain exactly one `state` of at least 22 characters and a `redirect_uri` equal to the one from step 1. Otherwise: `-32602`, and no browser opens.
4. The reply contains the redirect's query parameters. mpvx has already checked `state` **[H-30]** against the one in the URL. A refusal by the user arrives as a normal reply with `error=access_denied`. After 5 minutes, or if the user cancels: `cancelled`. A wrong `state` ends the sign-in with `-32603`.
5. The plugin exchanges the code and stores the token with `secrets.set`.

One sign-in at a time, **[H-30]** across all plugins; a second `auth.begin` gets `not_now`. A session ends when its plugin stops, or 10 minutes after `auth.begin`. Listener rules are unchanged ([Google Drive Spec §4.3](https://github.com/quiet-visage/mpvx-plugin-gdrive/blob/main/docs/google-drive-spec.md)). On Android, `auth.open` uses the platform's own sign-in (§13.5).

### 10.3 Settings

Declared in the manifest, drawn by mpvx with the existing rows, and stored in `config.toml`:

```toml
[plugin-gdrive]
enabled = true
save_container = "mkv"
max_active_transfers = 2
```

| Kind | Existing `SettingKind` | Extra fields |
| :--- | :--- | :--- |
| `toggle` | Toggle | |
| `choice` | Segmented (≤ 5) or Dropdown | `options: [{value, label}]` |
| `number` | Slider | `min`, `max`, `step` |
| `text` | Text | `placeholder`, `max_length` |
| `folder`, `executable` | Folder | Grants access (§7.3) |
| `button` | Button | `command` |

- `enabled` is reserved and exists for every plugin.
- **[H-31]** `max_length` is at most 4 096 bytes and lists have at most 64 entries, because the TOML reader has those limits. `min` < `max`, `step` > 0, and a `choice` has 2–32 options with different values. A `default` must be valid itself.
- **[H-31]** `settings.changed` always carries every setting of the plugin, not only the changed one.
- `key` is `[a-z][a-z0-9_]{0,31}`. Every setting has `label`, optional `help` and `group`, and a `default`.
- mpvx validates values before sending them. An invalid value in the file is reported like any other and replaced by the default.
- The tables are read by a custom codec, as `[keybinds]` is. Tables of plugins that aren't installed are kept unchanged.

### 10.4 Commands, Pages and Prompts

**Commands** appear where their `contexts` say: `player` (menu), `item` (video card menu), `link` (opened addresses that match `links`), `global` (shortcuts only).
- All commands are listed on the Keybinds page under the plugin's name, and stored in `[keybinds]` as ~~`plugin-<id>-<command>`~~ **[H-32]** `plugin-<id>_<command>`. Both parts can contain `-`, so with the old form the command `b-c` of plugin `a` and the command `c` of plugin `a-b` were the same key. Neither can contain `_`. Command IDs are at most 24 characters, so the key fits the 64-byte limit exactly.
- `Action` is a compile-time enum, so plugin commands use a separate table that is consulted **after** the built-in one. A default shortcut that is already taken is left unset.

**Pages.** `ui.page` fills the area above a plugin's settings, for content that changes, such as accounts. It is a list of sections, each with a title and rows. A row has an icon name from mpvx's set, a title, detail text, a state label, an optional progress bar and a menu of commands. A `steps` section shows numbered instructions with buttons.

**Prompts** (`ui.confirm`, `ui.form`, `ui.pick_file`, `ui.pick_folder`):
- **Only in response to the user.** They work while a `command.run` is unanswered, and otherwise fail with `not_now`. A plugin can't open a dialog out of nowhere.
- Every dialog shows the plugin's name and ID (I-80).
- `ui.form` supports the setting kinds plus `checklist`.
- `ui.pick_file` returns the file's **contents** (up to 1 MiB, **[H-32]** as base64, with the file name but not its folder), since the sandbox can't read the path. A larger file is refused in the dialog.
- **[H-32] Closing a dialog** without choosing gives `cancelled`; for `ui.confirm` it gives `{"confirmed": false}`. One dialog at a time per plugin, and a second one gets `not_now`.
- **[H-32] `ui.toast` and `ui.notify`** don't need a user action. `ui.toast` is limited to 200 characters and one every 5 s, `ui.notify` to one every 10 s. Beyond that they get `not_now`.
- **[H-32] `ui.page`** has at most 32 sections and 500 rows in total. Each message replaces the page.
- `ui.pick_folder` shows the remote folder browser, filled by `source.browse` and `source.create_folder`.

All text from plugins is shown as plain text, never as markup.

### 10.5 Jobs

`jobs.update` creates or changes a row in the jobs popover, which is today's transfers popover made generic:

```json
{"id":"t1","title":"Movie.mkv","detail":"Videos · me@example.com","state":"running","phases":[{"label":"Prepare","done":100,"total":100},{"label":"Upload","done":412,"total":1200}],"unit":"MB","eta_s":43,"actions":[{"label":"Pause","command":"pause","args":{"id":"t1"}}]}
```

- `state` is `queued`, `running`, `paused`, `failed` or `done`.
- mpvx redraws at most 4 times per second and keeps only the newest update of each job. Limit: 200 jobs per plugin.
- The plugin owns and saves its jobs. mpvx keeps nothing.

### 10.6 Reading the Playing Video

`player.read {load, offset, length}` returns up to 1 MiB as base64, plus the file's total `size`. **[H-33]** A larger `length` is reduced to 1 MiB (1 048 576 bytes). At or past the end, `data` is `""`. Fewer bytes than that come back only at the end of the file. A `length` of 0 gets `-32602`. It lets a plugin compute a checksum, read embedded data or extract the audio.

- **Only the open file.** `load` must be the current one, otherwise the reply is `stale`. A plugin can't name a path, so it can't read anything else.
- **Reading only.** mpvx reads the file and sends the bytes. It never passes a file handle, because a sandboxed plugin can turn a read-only handle into a writable one (§2.2).
- **Remote files** are read through `LibrarySource::open_range`, as cover images are today. They are refused with `not_now` on metered networks, like frame thumbnails.
- **Online videos** played through yt-dlp have no single file to read, so the reply is `unavailable`.
- **Pace:** at most 4 unanswered requests per plugin, handled on T11. **[H-33]** The fifth gets `not_now`. Going by §2.1, a plugin can read roughly 100 MiB/s. That is instant for a checksum and slow, but usable, for a whole film.
- mpv uses its own handle, so playback isn't affected apart from sharing the disk.

### 10.7 Adding Subtitles

`player.add_subtitles` adds one track to the open video:

```json
{"load":7,"title":"English (OpenSubtitles)","language":"eng","format":"srt","text":"1\n00:00:01,000 --> 00:00:02,000\nHello\n","select":true}
```

- `format` is `srt`, `vtt` or `ass`. `text` is UTF-8 and must fit in one message (§5.1).
- **The plugin sends text, never a path or URL.** mpvx writes it to a folder the plugin can't see, under a name mpvx chooses, and loads it with `Player::add_subtitle_file`. **[H-34]** That function takes only a path and `select` today. It gets a title and a language, which mpv accepts: `sub-add <url> [<flags> [<title> [<lang>]]]`. `select: false` uses the flag `auto`. The plugin can't replace the file afterwards.
- `select` is false by default: the track is listed, and the user's language settings decide.
- The track menu shows the plugin's name next to the title.
- At most 20 tracks per video per plugin; **[H-34]** the 21st gets `not_now`. The files are deleted when the video closes. A plugin that wants to offer them again keeps its own copy in `/cache`.

### 10.8 ~~Discord~~ Sockets of Other Programs

**[H-47] Discord support is removed.** It was only an example of what a plugin could do; nothing for it will be built. What stays is the rule behind it:

- **Plugins get no access to other programs' sockets,** and a manifest can't ask for it. Some of them, such as the session bus or the Wayland display, would give full control of the desktop.

~~Discord accepts Rich Presence updates on a Unix socket. The sandbox hides that socket, and sharing it directly would break whenever Discord restarts. So mpvx passes the data along:~~

- ~~mpvx creates `discord-ipc-0` in the plugin's `XDG_RUNTIME_DIR`, which is where existing Discord libraries look for it.~~
- ~~When the plugin connects, mpvx connects to the real socket. It looks for `discord-ipc-0` to `discord-ipc-9` in the user's runtime folder, and in the folders used by the Flatpak and Snap versions (P0-V8).~~
- ~~mpvx copies bytes in both directions without interpreting them. If Discord isn't running, the connection is closed and the plugin can try again later.~~
- ~~The plugin needs no `network` permission, so it can tell Discord what is playing and nobody else.~~
- ~~At most 2 connections per plugin.~~
- ~~Discord is the only app supported this way. Adding an app means changing mpvx.~~

### 10.9 Browser Sign-Ins

**[H-50]** Some videos can be saved only when signed in. yt-dlp can use a browser's cookies for that, but the sandbox hides browsers and the keyring. So mpvx reads the cookies itself and gives the plugin only those of one site.

**Settings.** mpvx has its own setting, because it does the reading. The plugin sees neither the browser nor the profile.

| Key in `[browser_sign_in]` | Values |
| :--- | :--- |
| `browser` | `none` (default), `firefox`, `chromium`, `chrome`, `brave`, `edge`, `vivaldi`, `opera`, `whale`, `other_firefox`, `other_chromium` |
| `profile` | Absolute path of a profile folder. Required for the two `other_…` values, optional for the rest. Shown as **Profile folder** with a folder picker. |

The two `other_…` values cover **any browser based on Firefox or Chromium**, such as LibreWolf, Zen or a Flatpak version of Chrome, which yt-dlp doesn't find by itself. They become `firefox:<profile>` and `chromium:<profile>`. Safari exists only on macOS.

**`cookies.get {url}` → `{site, cookies}`**, with `cookies` in Netscape format:

1. **Site.** The URL must be `http` or `https`. `site` is the registrable domain of its host, from libpsl (`www.bbc.co.uk` gives `bbc.co.uk`). A small built-in table maps other names of a site: `youtu.be` to `youtube.com`, `twitter.com` to `x.com`. IP addresses and names without a registrable domain (`localhost`, `co.uk`) get `-32602`. IP addresses are checked first, because libpsl answers `0.1` for `127.0.0.1`.
2. **Consent.** The first time for each plugin, site and browser, mpvx asks: "Let *Google Drive* use your *youtube.com* sign-in from *Firefox*? It can then do anything you can do on that site." This works only while a `command.run` is unanswered; otherwise `not_now`. Refusing gives `cancelled` and isn't remembered. Approvals are stored in `plugins.json` and can be removed on the plugin's page. Changing the browser asks again.
3. **Reading.** mpvx runs `yt-dlp --ignore-config --cookies-from-browser <browser> --cookies /proc/self/fd/<n>` outside the sandbox, without a URL, so nothing is downloaded. It uses the program chosen in Drive's **yt-dlp** setting, else `yt-dlp` from `PATH`. `<n>` is a `memfd` that starts with the line `# Netscape HTTP Cookie File`; yt-dlp refuses an empty one. **The complete set of cookies is never written to disk.**
4. **Filtering.** Kept are the cookies whose domain, without a leading dot, is `site` or ends in `.` + `site`. A `#HttpOnly_` prefix is ignored for this. Lines that don't have 7 fields are dropped. The `memfd` is then overwritten and closed.
5. **Result.** yt-dlp exits with 2 because there is no URL, so 0 and 2 count as success, and anything else as failure.

| Case | Answer |
| :--- | :--- |
| `browser` is `none` | `not_found`, "Choose a browser in Settings › Plugins" |
| No cookies for this site | `not_found`, "*Firefox* has no sign-in for *youtube.com*" |
| Profile missing, keyring locked, yt-dlp missing or failed, or no cookies at all | `unavailable`, with yt-dlp's last line starting with `ERROR` |
| Longer than 2 minutes, for example while the keyring waits for its password | yt-dlp is stopped; `unavailable` |
| More than 4 MiB in total, or 256 KiB for the site | `unavailable` |
| A second request while one is running | Waits for its turn |

- **The plugin asks again before every yt-dlp run,** because sites replace these cookies often. It passes them to yt-dlp through a `memfd` too, and never stores them.
- The value of `cookies` is replaced by `«redacted»` in logs and with `--plugin-dev`.
- **What stays possible:** a plugin that has been allowed to use a site can act as the user there. That is why only official plugins on the signed list can have this permission, and those that the user runs with `--plugin-dev` (I-83).
- **What doesn't work:** sites whose sign-in belongs to a completely different domain. The job then shows yt-dlp's message.

---

## 11. Distribution

### 11.1 Sources

| Source | Trust | Consent |
| :--- | :--- | :--- |
| **Bundled** | Shipped in the mpvx package | None at install. Permissions are listed on its page. |
| **Index** | Reviewed, pinned by hash, signed index | Permissions dialog |
| **Unlisted** (`owner/repo`) | None | The same dialog, with "mpvx hasn't reviewed this plugin" and a danger button. May be run without isolation (§7.4). |
| **Development** (`--plugin-dev <folder>`) | The person running the command | None. Lasts for that run. Isolated unless `--plugin-no-sandbox` is added. |

### 11.2 Bundled Plugins

- Installed in `<prefix>/lib/mpvx/plugins/<id>/`, read-only, enabled unless `config.toml` says otherwise. ~~v1 bundles only `gdrive`.~~ mpvx bundles none (I-83); packagers can.
- They run in the sandbox like any other plugin.
- They can be disabled but not removed.
- If the index has a newer version, it is offered as an update and installed in the user's folder. The higher version runs.

### 11.3 Index

The repository `quiet-visage/mpvx-plugins` holds one file per plugin, changed through reviewed pull requests. Each release publishes `index.json` and `index.json.sig`.

```json
{
  "index": 1,
  "serial": 42,
  "expires": "2027-03-22T00:00:00Z",
  "plugins": [
    {
      "id": "mcp",
      "name": "MCP",
      "description": "Let AI assistants control mpvx.",
      "repo": "quiet-visage/mpvx-plugin-mcp",
      "official": true,
      "versions": [
        {
          "version": "1.0.0",
          "protocol": 1,
          "min_mpvx": "0.2.0",
          "permissions": ["player.observe", "player.control", "library.read"],
          "assets": {
            "linux-x86_64": {
              "url": "https://github.com/quiet-visage/mpvx-plugin-mcp/releases/download/v1.0.0/mcp-1.0.0-linux-x86_64.tar.gz",
              "size": 4800000,
              "sha256": "0000000000000000000000000000000000000000000000000000000000000000"
            }
          }
        }
      ],
      "revoked": []
    }
  ]
}
```

- **[H-36] Where it is:** `https://github.com/quiet-visage/mpvx-plugins/releases/latest/download/index.json`, and the same with `.sig`. Limits: 4 MiB, 15 s. This address isn't part of GitHub's API and doesn't use up its rate limit.
- **[H-36] The two files are downloaded separately,** so a release published in between gives a pair that doesn't match. After a failed check mpvx downloads both once more; then it keeps the last good copy, which is saved with its signature and checked again when read.
- **Signature:** Ed25519 over the exact bytes of `index.json`. **[H-36]** `index.json.sig` is the 64 raw bytes. The signature is checked before the JSON is parsed. Two public keys are compiled into mpvx, the current one and its successor, so a key can be replaced without breaking old versions. **[H-51]** The owner signs by hand, with a key kept offline.
- **Old or withheld copies:** mpvx refuses a `serial` lower than the last one it saw; **[H-36]** the same `serial` is accepted. An `index` number other than 1 is refused ("needs a newer mpvx"). An index more than 30 days past `expires` still works for browsing, but new installs show a warning.
- **`revoked`:** an installed version on this list is stopped and disabled, with a notice.
- **Assets** are keyed by `linux-x86_64`, `linux-aarch64` or `any` (scripts).
- **Rules for listed plugins:** public source, a license, a release built by GitHub Actions, and [immutable releases](https://docs.github.com/en/code-security/concepts/supply-chain-security/immutable-releases) turned on, so assets and tags can't change after publication. The index repository's CI checks the build attestation and the hash. mpvx itself checks only the signature and the hash.

### 11.4 Installing and Updating

1. Download to a temporary file. Stop at the listed `size`, and compare the SHA-256.
2. Unpack with the system's `tar` **inside a sandbox** that has no network and can write only to an empty staging folder. Limits: 60 s, 200 MiB, 5 000 files. **[H-37]** `tar` has no such limits. mpvx sets `RLIMIT_FSIZE` to 200 MiB, checks the staging folder every 100 ms while `tar` runs, kills it when a total is exceeded, and checks once more at the end. Any exit code other than 0 fails the install.
3. Check the result: no symlinks or special files, **[H-37]** no file with more than one link, no names that aren't UTF-8, `mpvx-plugin.json` at the top (not in a folder), a valid manifest, and `id`, `version` and `permissions` equal to the index entry.
4. Show the permissions dialog. For an update, show it only if permissions were added, with the new ones marked.
5. Move the folder to `$XDG_DATA_HOME/mpvx/plugins/<id>/<version>/` and record it in `plugins.json`.
6. Restart the plugin. If the new version fails before reaching `Ready`, go back to the previous one, which is kept until the next successful update.

- **Checking for updates:** when the Plugins page or the dialog **Get plugins** is opened, and at most once a day if at least one non-bundled plugin is installed. A setting turns this off.
- **Updates are never installed without a click** in v1.
- **Unlisted plugins** use the repository's latest release and the asset digest from GitHub's API ~~(P0-V3)~~.
  - **[H-37] The digest** is `sha256:` and 64 hex digits, seen in live answers. It can be `null`: GitHub added digests in June 2025, and a file from 2023 has none. Such a release is refused ("This release has no checksum").
  - **[H-37] Which file:** the one whose name ends in `-linux-<arch>.tar.gz`, else the one ending in `-any.tar.gz`. None or several: refused, with the names mpvx looked for.
  - **[H-37] "Latest"** is GitHub's choice, which goes by the date of the commit, not by version. mpvx offers it as an update only if its version is higher than the installed one.
  - **[H-37] Limits:** without signing in, GitHub allows 60 API requests per hour and IP address. On `403` or `429` mpvx stops until `x-ratelimit-reset` or `Retry-After`, and says when to try again. It never retries by itself.
  - mpvx remembers the numeric repository ID and refuses updates if it changes, which protects against a renamed or deleted account being taken over.
- **What GitHub says about a repository** (I-82) comes from `api.github.com/repos/<owner>/<name>`, only for repositories in the index.
  - **When:** 300 ms after its plugin was selected, so arrow keys don't ask about every row they pass. If checking for updates is turned off, only after a click on **Load from GitHub**. GitHub can see which plugins somebody looks at.
  - **Kept for 24 hours** (§11.5). If GitHub can't be asked, an older copy is shown.
  - **The last 10 requests** that GitHub allows in an hour are left for installing.
  - **The picture** comes from `avatars.githubusercontent.com` and nowhere else, as PNG or JPEG of at most 1 MiB.

### 11.5 Files

| Path | Content |
| :--- | :--- |
| `$XDG_DATA_HOME/mpvx/plugins/<id>/<version>/` | Installed plugins |
| `$XDG_STATE_HOME/mpvx/plugins.json` | Active versions, approved permissions, isolation overrides, failure state, scheme rules, last index `serial` |
| `$XDG_STATE_HOME/mpvx/plugins/<id>/` | The plugin's `/state` |
| `$XDG_CACHE_HOME/mpvx/plugins/<id>/data/` | The plugin's `/cache` |
| `$XDG_CACHE_HOME/mpvx/plugins/<id>/mirror/` | The library mirror; not visible to the plugin |
| `$XDG_CACHE_HOME/mpvx/plugins/<id>/subtitles/` | Subtitles of the open video (§10.7); not visible to the plugin |
| `$XDG_CACHE_HOME/mpvx/repositories/` | What GitHub says about the plugins somebody looked at: `<owner>+<name>.json` and the picture |
| `$XDG_RUNTIME_DIR/mpvx/<id>/` | Sockets. One subfolder per mpvx window. |

`plugins.json` is written atomically and locked, because several mpvx windows can be open. Removing a plugin deletes its versions and cache, and asks whether to delete its state and secrets as well.

---

## 12. User Interface

### 12.1 Settings › Plugins

Replaces the **Cloud** page.

- **Installed:** icon, name, version, one-line status, and a switch. Clicking a row opens the plugin's page.
- ~~**Available:** official plugins first, then other index entries, each with **Install**.~~
- ~~**Install from GitHub…** takes `owner/repo`.~~
- **Get plugins…** opens a dialog (I-82):
  - On top, a field for `owner/repo` with **Install…**.
  - On the left, the plugins of the index in two groups, *Official plugins* and *Community plugins*, by name. Installed ones stay in the list, with a check mark.
  - On the right, the selected plugin: name, ID, version, description, repository and **Install**. Below it, what GitHub says about the repository (§11.4): the owner's picture, name, description, stars, forks, open issues, language and the last push.
  - Nothing is selected at first. Up and Down select; Esc and **Done** close it. The permissions dialog (§12.2) opens on top.

| State | Status text |
| :--- | :--- |
| **[H-38]** Turned off | "Off" |
| **[H-38]** `Stopping` | "Stopping…" |
| `Stopped` | "Starts when needed" |
| `Starting`, `Ready` | "Running" |
| `Backoff` | "Restarting…" |
| `Failed` | "Stopped after repeated errors", **Restart** |
| `Blocked` | The reason, with its fix (§7.4) |

**A plugin's page,** top to bottom: its `ui.page` content, its settings, then **Permissions**, **Show log**, **Homepage**, **Restart** and **Remove**. The rail shows a direct entry for each enabled plugin with a page, so *Google Drive* stays one click away.

### 12.2 Permissions Dialog

Plugin name, author, version and where it comes from; then the permissions as sentences (§7.2), with `network` and `player.open_uri` emphasized; then **Cancel** (focused) and **Install**.

### 12.3 When a Plugin Is Missing or Off

- A library folder with a known scheme but no running plugin stays in the sidebar, dimmed, with a banner: "*Google Drive* is turned off", **Turn on**. If it isn't installed: **Install**.
- Playing such an item from history or a playlist shows the same message.
- mpvx never removes these folders or entries by itself.

---

## 13. Google Drive Plugin

Repository: `quiet-visage/mpvx-plugin-gdrive`, C++, built on `sdk/cpp`. ~~Bundled and enabled by default.~~ An optional plugin (I-83). `mpvx --plugin-dev <its build folder>/package` runs it.

### 13.1 Where the Code Goes

| Today | Destination |
| :--- | :--- |
| `http.*`, `json.*`, `run_process` | `sdk/cpp`, shared |
| `drive_stream.*` | **mpvx:** `remote_stream.cpp`. Google's URLs and `403` reasons: plugin. |
| `drive_index.*` | **mpvx:** tree and queries, `remote_index.cpp`. Listing and change queries: plugin. |
| `drive_source.*` | **mpvx:** `remote_source.cpp` |
| `secret_store.*` | **mpvx** |
| `oauth.*` | **mpvx:** loopback listener. PKCE and token exchange: plugin. |
| `token_provider`, `accounts`, `drive_api`, `links`, `ytdlp`, `transfer_queue`, `recent_cache`, `wire/*` | Plugin |
| `service.cpp`, `cloud.hpp` | Dissolved. Each method maps to a message (§13.2). |
| `cloud_controller.*` | Plugin logic, plus the generic `plugin_controller` |
| `cloud-page`, `cloud-widgets`, `save-dialog` | Replaced by `ui.page` and `ui.form` |
| `drive-browser`, `transfers-popover` | Generic `remote-browser`, `jobs-popover` |
| `tests/test_cloud_*`, `fake_google` | With the code they test. `fake_google` goes to the plugin; mpvx gets a small generic HTTP range server. |

### 13.2 Feature Mapping

| Feature | Through |
| :--- | :--- |
| Import `client_secret.json`; enter it by hand | `ui.pick_file`; `ui.form` |
| Setup steps, accounts, OAuth clients | `ui.page` |
| Sign in, reconnect | `auth.*`, `secrets.*` |
| Library folders, sync, offline and sign-in banners | `source.roots`, `library.sync`, `library.page` |
| Add a Drive folder | A command, then `ui.pick_folder` |
| Play, seek, token renewal, "Play anyway" | `source.open`, `source.renew` |
| Drive links | `links`, `source.resolve_link` |
| Save what's playing | A `player` command, `player.ytdl`, then `ui.form` |
| Duplicate check, playlist selection | `ui.confirm`, `ui.form` with `checklist` |
| Transfers | `jobs.*`, `plugin.set_autostart`, `ui.notify` |
| Open in Drive | An `item` command that replies with `open_url` (§5.6) |

### 13.3 Migration

Runs once, before the plugin first starts (`src/plugin/legacy_drive.cpp`). Only the plugin from the signed list, a bundled one and one started with `--plugin-dev` get the data. An unlisted plugin doesn't, whatever its ID is:

| Data | Action |
| :--- | :--- |
| `[cloud]` | Copied to `[plugin-gdrive]` with the same keys, ~~`enabled` included~~ without `enabled` (I-83). `[cloud]` stays in the file, with the note `copied_to_plugin = true`. The languages of mpvx's own subtitle setting go to `subtitle_languages`. **[H-50]** `cookies_from_browser` goes to `browser` in `[browser_sign_in]` instead. mpvx asks once per site after the update. |
| `cloud-accounts.json`, `transfers.json` | Copied to the plugin's state folder. The originals stay. |
| Keyring entries `gdrive-refresh`, `gdrive-client-secret` | Copied to `plugin:gdrive`. The originals stay. |
| **[H-39]** `cloud-secrets.json`, used where there is no keyring | Copied the same way. The first draft forgot it, so these users would have had to sign in again. |
| **[H-39]** Unfinished transfers | `plugin.set_autostart` is turned on. Otherwise they would wait until Drive is next used. |
| **[H-39]** `staging_dir`, `ytdlp_path` in `[cloud]` | Checked like a new choice (§7.3). If refused, the setting is empty and Drive's page says why. |
| Files being prepared for upload | ~~Moved to the plugin's cache folder~~ **[H-39]** Copied, or linked if on the same disk. Moving them would break going back, because the old `transfers.json` still points to them. If they can't be linked, these transfers start again from the beginning. `staging_dir` in the copied `transfers.json` is emptied, which means the plugin's own folder, unless the user had chosen another. |
| Drive index and avatars | Not migrated. Rebuilt at the first sync. |
| Library folders, history, playlists | **Unchanged.** URIs and history keys stay the same. |

**Originals are kept for two releases,** so going back to an older version works without signing in. An older version may then repeat a transfer that has finished since. The migration can be interrupted and repeated: copy, sync to disk, then record it as done in `plugins.json` (`drive_moved`). **[H-39]** It holds the existing lock on `transfers.json`. If another mpvx window has it, the migration waits for the next start, and Drive stays off until then with the message "Close the other mpvx window" (`BlockReason::NotReady`). A locked keyring also postpones it; a missing entry doesn't.

### 13.4 yt-dlp

yt-dlp moves with the plugin and runs inside its sandbox. (mpv's own use of yt-dlp for playback isn't affected.) Three things need checking before Phase 4 (P0-V4, P0-V7):

- **A yt-dlp outside `/usr`:** choosing it in Settings grants access to that file (§7.3). An installation spread over many files, such as a virtual environment, won't work; the message recommends the standalone binary.
- **[H-40] YouTube needs a JavaScript runtime.** yt-dlp's documentation says so, and that only `deno` (2.3.0 or later) is used without being asked for. Others, such as `node` 22, need `--js-runtimes`. Neither is in `/usr/bin` on the development machine, and `deno` is often installed in the home folder, which the sandbox hides. So the plugin gets an `executable` setting **JavaScript runtime**, passes it with `--js-runtimes`, and says clearly when none is found.
- **yt-dlp's helper programs,** such as `ffmpeg` ~~and a JavaScript runtime~~, must be in `/usr/bin`. yt-dlp and `ffmpeg` do start in the §7.1 sandbox; a complete download hasn't been tried.
- ~~Browser cookies: the sandbox hides browser profiles and the keyring that decrypts Chromium's cookies. Proposed: mpvx exports the cookies itself, limited to the site being saved, after a one-time confirmation. yt-dlp can't do that: its FAQ says the export contains the cookies "for ALL sites", and it has no filter. mpvx would have to run yt-dlp outside the sandbox, filter the file itself, and know every domain a site uses for its sign-in. The complete file must never reach a folder a plugin can see. If that proves impractical, only Firefox is supported, through a read-only view of its profile (open question 2).~~
- **[H-50] Browser cookies** work with every browser yt-dlp supports, and with others based on Firefox or Chromium, through `cookies.get` (§10.9). The plugin calls it before each yt-dlp run if a browser is chosen. If the answer is `not_found`, `cancelled` or `not_now`, it continues without cookies.

### 13.5 Android

**Open since I-83:** linking Drive into the app, as described here, ships it with mpvx on Android. The alternative is a separate build of the app with Drive.

Android doesn't let apps [run programs from their own data folder](https://developer.android.com/about/versions/10/behavior-changes-10), and bubblewrap isn't available. So on Android:

- The plugin is a static library linked into the app. It runs on its own thread and talks through `InProcessTransport`: the same messages and JSON, over two in-memory queues. **The Drive code can't tell the difference.**
- There is no isolation and no crash protection. That is acceptable only because this code ships inside mpvx.
- Only linked plugins exist. Installing is hidden through `caps::plugin_install = false`.
- Host services use the Android versions planned in [Android Port Spec §7](android-port-spec.md): system certificates, Keystore for secrets, the platform sign-in for `auth.open`.
- yt-dlp and Save to Drive stay unavailable (`caps::ytdlp`).
- The plugin's `main` is therefore only a few lines around `int run(Transport&)`, and the plugin must not use process-wide state such as signal handlers, `exit()` or the working directory.

---

## 14. MCP Plugin

Lets assistants such as Claude control mpvx through the Model Context Protocol. Repository: `quiet-visage/mpvx-plugin-mcp`, written in Go with the official SDK. **Not bundled, and off until installed**, because it lets other programs control the player.

### 14.1 Connecting

With MCP's stdio transport, [the client starts the server](https://modelcontextprotocol.io/specification/2026-07-28/basic/transports/stdio.md). mpvx starts plugins. The same program therefore has two roles:

```mermaid
flowchart LR
    C["MCP client"] -- "starts; stdio" --> B["mpvx-mcp --stdio<br/>(bridge)"]
    B -- "Unix socket" --> P["mpvx-mcp<br/>(plugin)"]
    P -- "JSON lines" --> M["mpvx"]
```

The client is configured with a command that doesn't change between versions:

```json
{ "mcpServers": { "mpvx": { "command": "mpvx", "args": ["--plugin-exec", "mcp", "--stdio"] } } }
```

- `mpvx --plugin-exec <id> [args]` runs the active version of a plugin in its normal sandbox, without opening a window or loading the UI.
  - **[H-41]** mpvx stays running as the parent and starts the plugin from its main thread. If it replaced itself with `bwrap`, the plugin would be tied to the *thread* of the MCP client that started it, and would die with that thread (§2.2).
  - **[H-41]** stdin, stdout and stderr go straight to the plugin. mpvx itself writes nothing to stdout, because MCP allows only its own messages there. mpvx exits with the plugin's exit code. MCP clients stop a server by closing stdin, then `SIGTERM`, then `SIGKILL`; each of these ends the plugin too.
  - **[H-41]** If the plugin isn't installed, is turned off or blocked, or needs approval, mpvx prints the reason to stderr and exits with code 3. It never asks a question here.
- The socket is in the plugin's runtime folder, which only the user can access. Neither role needs `network`.
- **Several mpvx windows:** the bridge uses the most recently started one. **[H-41]** It tries the sockets from newest to oldest and skips those that refuse the connection, which a crashed mpvx leaves behind. It stays with that window until the connection ends.
- **mpvx not running:** tools reply "mpvx isn't running". The bridge doesn't start it.
- The current MCP revision (2026-07-28) [removed the `initialize` handshake](https://modelcontextprotocol.io/specification/2026-07-28/changelog.md), and older clients still use it. The SDK handles both ~~(P0-V6)~~ **[H-41]** from version 1.7.0 on, according to its README; use 1.9.1 or later. That is the main reason not to write this by hand.

### 14.2 Tools

| Tool | Uses |
| :--- | :--- |
| `get_status`, `list_chapters` | `player.status`, `player.chapters` |
| `play`, `pause`, `stop`, `seek`, `next`, `previous`, `set_volume`, `set_mute`, `set_speed`, `set_loop`, `set_fullscreen`, `select_track` | `player.*` |
| `search_library`, `list_folder`, `continue_watching` | `library.*` |
| `play_item`, `queue_item`, `queue_items`, `get_queue`, `play_queue_item`, `remove_from_queue`, `clear_queue` | `player.open {item}`, `queue.*` |
| `list_playlists`, `get_playlist`, `play_playlist` | `playlists.*` |
| `create_playlist`, `save_queue_as_playlist`, `add_to_playlist`, `remove_from_playlist`, `move_in_playlist`, `rename_playlist`, `delete_playlist`, `restore_playlist` | `playlists.*`, with `playlists.write` |
| `set_watched` | `library.set_watched`, with `history.write` |

### 14.3 Safety

- **Tools accept item IDs, never paths or URLs.** The plugin doesn't request `player.open_uri`, so even a misled assistant can only play what is already in the library.
- **Titles are untrusted.** A file name or a downloaded video's title can contain text aimed at the assistant. Tool results return them as separate data fields, with a description that says so.
- Read-only tools are marked as such, so clients can ask before the others. **[H-41]** These marks are hints. The protection is the plugin's permissions, not the client.
- A toast says "An assistant connected to mpvx" the first time a client connects in a session.

---

## 15. Example Plugin: Chapter Skipper

In `examples/plugins/chapter-skipper/`. It skips chapters named *Opening*, *Ending*, *Intro* and so on. It uses only Python's standard library, and has no network access and no settings.

`mpvx-plugin.json`:

```json
{
  "manifest": 1,
  "id": "chapter-skipper",
  "name": "Chapter Skipper",
  "version": "1.0.0",
  "description": "Skips chapters named Opening, Ending, Intro or Credits.",
  "author": "mpvx",
  "license": "GPL-3.0-or-later",
  "protocol": 1,
  "run": { "runtime": "python3", "entry": "main.py", "min_version": "3.10" },
  "activation": ["player"],
  "permissions": ["player.observe", "player.control"]
}
```

`main.py`:

```python
import json, re, sys

SKIP = re.compile(r"\b(op|ed|opening|ending|intro|outro|credits|preview)\b", re.I)
done = set()  # skip each chapter once, so seeking back into it works

def send(**msg):
    print(json.dumps({"jsonrpc": "2.0", **msg}), flush=True)

for line in sys.stdin:
    msg = json.loads(line)
    match msg["method"]:
        case "initialize":
            send(id=msg["id"], result={"protocol": 1, "subscribe": ["player.chapter"]})
        case "player.chapter":
            c = msg["params"]
            key = (c["load"], c["index"])
            if key not in done and c["end"] and SKIP.search(c["title"]):
                done.add(key)
                send(method="player.seek", params={"to": c["end"], "load": c["load"]})
        case "shutdown":
            send(id=msg["id"], result=None)
            break
```

This has been run against recorded messages. It relies on ~~three~~ **[H-42]** five protocol rules, so they are requirements:
- `ping` is sent only to plugins that ask for it (§5.5). This one doesn't answer it.
- Notifications never get a reply, not even an error. This plugin sends its seeks that way, so every message it receives has a `method`.
- `title` is always a string, empty if the chapter has no name.
- **[H-42]** `player.chapter` always has an object with `load` and `index`. It isn't sent when there is no chapter (§5.4).
- **[H-42]** `"result": null` is a valid reply (§5.2). This plugin answers `shutdown` that way.

The folder's README is the tutorial: run it with `mpvx --plugin-dev examples/plugins/chapter-skipper`, change the pattern, and publish it.

---

## 16. Build & Code Organization

```cmake
option(MPVX_ENABLE_PLUGINS "Plugin host (libcurl, OpenSSL, glaze)" ON)
set(MPVX_PLUGIN_SOURCE "" CACHE PATH "Folder of a plugin written in C++, to build and test it with mpvx")  # never installed
```

- `mpvx_plugin` takes over the role and rules of `mpvx_cloud`: it is the only library in mpvx that sees glaze and curl.
- **Drive** ~~is fetched with CPM, pinned to a tag and hash~~ isn't built or installed with mpvx (I-83, I-84). On Linux it builds `mpvx-gdrive`; on Android it is linked into the app. `sdk/cpp` is used from the parent build if present, and fetched otherwise, so the plugin's repository also builds alone. A native plugin may load libraries only from `/usr` or its own folder (`$ORIGIN`), since nothing else is visible in the sandbox.
- **`MPVX_ENABLE_PLUGINS=OFF`** behaves like `MPVX_ENABLE_CLOUD=OFF` did: remote library folders are kept but not scanned.
- ~~`bubblewrap` becomes a recommended package dependency~~ **[H-48] mpvx packages require `bubblewrap`** (`Depends`, `Requires`) when built with `MPVX_ENABLE_PLUGINS=ON`, and `scripts/setup-deps.sh` installs it. mpvx itself still starts without it; plugins are then `Blocked` (§7.4).
- `mpvx-plugin-launch` (§7.1) is installed in `<prefix>/lib/mpvx/`. It uses only system calls and links nothing from mpvx. Linux only.
- **[H-48] AppArmor profile.** Without it, Ubuntu is expected to block `bwrap` (§7.4). It follows the one Ubuntu ships for Flatpak:

  ```
  abi <abi/4.0>,
  include <tunables/global>

  profile mpvx-plugin-launch /usr/lib/mpvx/mpvx-plugin-launch flags=(unconfined) {
    userns,
    include if exists <local/mpvx-plugin-launch>
  }
  ```

  - **Only the launcher gets it,** not mpvx. It restricts nothing; it only allows user namespaces. As with Flatpak's profile, another program could start the launcher to get around Ubuntu's restriction. The launcher therefore runs nothing but `bwrap`.
  - **The path** is filled in from the install prefix. `cmake --install` puts the file in `<prefix>/share/mpvx/apparmor/` and doesn't touch `/etc`.
  - **Packages** for systems that have `/etc/apparmor.d/abi/4.0` install it as `/etc/apparmor.d/mpvx-plugin-launch`, load it, and unload it on removal. Other packages leave it out.
  - **Without a package,** the user runs `sudo install -m 644 <prefix>/share/mpvx/apparmor/mpvx-plugin-launch /etc/apparmor.d/` and `sudo apparmor_parser -r /etc/apparmor.d/mpvx-plugin-launch` once.
  - mpvx has no Linux packages yet. These rules apply when it gets them.

**Command line.** `main.cpp` treats its first argument as the file to open, so these are handled before that:

| Option | Purpose |
| :--- | :--- |
| `--plugin-dev <folder>` | Run mpvx with this plugin loaded. Messages are printed to stderr, with secrets and headers replaced by `«redacted»`. |
| `--plugin-no-sandbox` | With `--plugin-dev`: run it without isolation (§7.4) |
| `--plugin-check <folder>` | Check the manifest, start the plugin, do the handshake and shutdown, and report. No window. For authors' CI. |
| `--plugin-exec <id> [args]` | §14.1 |

**[H-43] Details.** `--plugin-dev <folder>` can be followed by a file to open. `--plugin-no-sandbox` without `--plugin-dev`, a missing argument, or any other option starting with `--plugin-` prints a usage message and exits with code 2; it is never treated as a file name. `--plugin-check` exits with 0 if everything passed and 1 if not, and lists every problem on stderr. The renderer's crash recovery starts mpvx again with the same arguments, so these options must be handled before it.

---

## 17. Security Summary

**Threats considered:** a malicious plugin, a harmless plugin with a vulnerability, a compromised plugin repository, and a compromised index repository.

| Threat | Protection |
| :--- | :--- |
| Plugin reads the user's files or browser data | Sandbox; no home folder (§7.1). With `player.read_file`, only the open video. |
| Plugin changes the user's files | It never gets a path or handle to them (§10.6) |
| Plugin controls the desktop or runs programs outside the sandbox | No session bus, no display, no mpv passthrough. Landlock covers abstract sockets on Linux 6.12 and later (§7.5). |
| Plugin reads another plugin's data or passwords | Separate folders; mpvx sets the keyring prefix (§10.1) |
| Plugin uses mpvx to reach other servers | `stream_hosts`, `auth_hosts`, checked redirects (§8.2) |
| Plugin imitates mpvx or another site | Dialogs name the plugin and need a user action. Text is never markup. |
| Plugin crashes mpvx with crafted messages | Size limits and fuzzed parsers (§19.4) |
| A plugin's release is replaced | Pinned SHA-256; immutable releases |
| The index repository is taken over | Signature made by hand with a key that isn't stored in the repository **[H-51]** (§11.3); `serial` |
| A repository name is taken over | Numeric repository ID (§11.4) |
| An update quietly asks for more | New permissions need approval |
| An unlisted plugin talks the user into turning isolation off | Never offered at install; a separate confirmation, a visible label, and a reset on update (§7.4) |

**Remaining risk:** a reviewed plugin can still misuse what the user approved (§7.5).

---

## 18. Edge Cases

| Case | Behaviour |
| :--- | :--- |
| Plugin dies during playback | Video continues; the plugin restarts in the background (§8.3). |
| Plugin dies during a library sync | The last complete mirror stays. The sync restarts from the saved cursor. |
| Plugin dies while a dialog is open | The dialog closes with "*Name* stopped". |
| The video changes while a plugin reads it or prepares subtitles | The next `player.read` or `player.add_subtitles` fails with `stale`. |
| ~~Discord starts late or restarts~~ | ~~The plugin's connection closes; its next attempt reaches the new socket (§10.8).~~ **[H-47]** Removed |
| Kernel older than 6.12 | Plugins run, with the gap described in §7.5. |
| mpvx quits during an upload | The plugin has saved its progress as it went. It resumes at the next start (`set_autostart`). |
| Two mpvx windows | Each has its own plugin processes, and they share `/state`. Plugins must lock what they write; Drive keeps its existing lock on `transfers.json`, and merges `cloud-accounts.json` (I-79). |
| Plugin updated while another window uses it | Versions have separate folders, so the other window keeps running the old one. The version in use is locked and not deleted. |
| Laptop suspended | T9's timers use `CLOCK_MONOTONIC`, which stops during suspend, so nothing times out on wake-up. |
| Network changes | §7.1 (`resolv.conf`). mpvx asks for a sync when the window gets focus. |
| Python missing or too old | `Blocked`: "Needs Python 3.10 or newer". |
| Plugin needs a newer mpvx | Not offered in the index. An installed one is `Blocked` with a message. |
| Two plugins claim one scheme | The second can't be enabled; the message names the first. |
| `config.toml` has an invalid plugin setting | Reported, and the default is used. |
| The disk is full during an install | The staging folder is deleted; the old version is untouched. |
| The clock is wrong, so the index looks expired | Only a warning (§11.3). |
| A distribution without `/usr/bin` (NixOS) | Not supported in v1. The isolation check fails and explains (§7.4). |
| mpvx runs in a container | Works if nested user namespaces are allowed; otherwise §7.4. |

---

## 19. Testing & Verification

### 19.1 Unit Tests (`tests/test_plugin_*.cpp`)

| Area | Cases |
| :--- | :--- |
| Channel | Messages split and joined at any byte. Non-JSON output. Oversized line. Replies out of order. Same `id` in both directions. Cancel. |
| Manifest | Every rule in §4.2. Unknown fields accepted; unknown permissions and runtimes refused. |
| `SchemeTable` | All `gdrive://` forms **[H-44]** (`file`, `folder`, `root`, `drive`, `shared-with-me`) give the same results as `parse_cloud_uri` and `drive_history_key` today, checked against the existing test inputs in `tests/test_config.cpp`. IDs with `.` or `~` are the one intended difference (§3.4). |
| Supervisor (fake clock) | Every transition in §6.1. Backoff times. Five failures. No restart after disabling. |
| Permissions | Each method is refused without its permission. The test walks the method table, so a new method can't be forgotten. |
| `RemoteIndex` | The existing tree, shortcut and multi-parent tests, moved. Reset keeps the old tree until `done`. Damaged file. |
| `RemoteStream` | The existing `DriveStream` tests against a generic range server. Renewal, host check, redirect to a foreign host, plugin down. |
| Index and installer | Bad signature, old `serial`, wrong hash or size, path traversal, symlink, too many files, mismatched manifest. |
| Migration | From real `[cloud]`, accounts and transfers files. Interrupted at each step, then repeated. |
| `player.read` | Start, end and past the end of a file. Old `load`. Local, remote and online videos. Fifth unanswered request. |
| `player.add_subtitles` | Each format. Invalid UTF-8. Old `load`. 21st track. A title containing `/` or `..` has no effect on the file name. |
| Isolation rules | Every cell of the §7.4 table. Reset on update, and on a move to the index. |

### 19.2 Integration Tests (Real Processes)

- **`tests/support/fake-plugin`** (Python) misbehaves on request: exits, hangs, floods, prints garbage, ignores `shutdown`, starts a detached child.
- **Sandbox:** a plugin that tries to read the home folder, another plugin's state, the session bus and the network, and must fail each time. This repeats the §2.2 probes. It is skipped with a visible message where `bwrap` doesn't work.
- **Closed gaps:** with `network` on, connecting to an abstract socket fails (Linux 6.12 and later). `ffmpeg` and `yt-dlp` start. A plugin made of two Python files runs. No descriptor other than stdin, stdout and stderr is open in the plugin.
- ~~Discord relay against a stand-in server that is missing, starts late and restarts.~~ **[H-47]**
- **Spawning thread:** a plugin is still alive after unrelated threads have come and gone (§2.2).
- **The example plugin** with libmpv and a generated clip that has chapters: playback jumps past *Opening*, and doesn't when the user seeks back.
- **Drive** against `fake_google`: all existing test cases that apply, over real pipes **and** over `InProcessTransport`.
- **Kill test:** `SIGKILL` the Drive plugin during playback, sync and upload. Playback must show no error.

### 19.3 UI Tests

Plugins page states, permissions dialog (default focus on **Cancel**), missing-plugin banner, form and folder browser, jobs popover, and a page generated from a manifest.

### 19.4 Fuzzing

`fuzz_plugin_envelope`, `fuzz_plugin_manifest`, `fuzz_plugin_index`, `fuzz_plugin_page` and `fuzz_scheme_template`, with the existing driver. Same acceptance as [Google Drive Spec §12.4](https://github.com/quiet-visage/mpvx-plugin-gdrive/blob/main/docs/google-drive-spec.md).

### 19.5 Performance

| Measure | Limit |
| :--- | :--- |
| Extra time to first frame for Drive, compared with today, against `fake_google` | ≤ 10 ms with the plugin running, ≤ 50 ms when it must start first |
| Extra seek time | None measurable; seeks send no messages |
| Startup time of mpvx with Drive enabled but never used | No change |
| GUI frame times during a 100 000-item sync | No change |

Measured on 2026-12-23 with the hidden test `[.speed]` (debug build, `fake_google`, medians). The first three rows are from an idle computer; the others from one that was running a game at the same time.

| Measure | Built in | Plugin |
| :--- | :--- | :--- |
| First frame, plugin running | 6.4 ms | 6.8 ms |
| First frame, plugin must start first | 6.4 ms | 28.8 ms |
| Seek to a part that isn't loaded | 6.0 ms | 6.1 ms |
| Start of the plugin host, without / with an unused Drive plugin | 0.24 ms | 0.24 ms |
| The GUI thread's calls to the host, idle / during a 100 000-item sync | 0.131 ms | 0.137 ms |

The numbers depend on the computer's power profile. In the low-power profile the first frame takes 10.9 ms, 11.6 ms with the plugin, and 59.7 ms if it must start first: 48.8 ms more, just within the limit.

Frame times of a real window haven't been measured.

---

## 20. Phased Implementation Plan

Each phase leaves mpvx releasable. Drive keeps working from inside mpvx until Phase 5.

### Phase 0: Checks and groundwork

| ID | Verify | If false |
| :--- | :--- | :--- |
| P0-V1 | glaze's reflection backend compiles with clang-p2996 for Android | Write the Android decoding with glaze's non-reflection metadata |
| P0-V2 | The §7.1 command works on current Ubuntu, Debian, Arch and Fedora with default security settings. **[H-45]** Outside a container, and with `mpvx-plugin-launch`: it sets `no_new_privs`, which can stop AppArmor from switching to Ubuntu's `bwrap` profile. **[H-48]** On Ubuntu 24.04 and 26.04, both with and without the profile from §16. | Document the fix per distribution in the §7.4 message. **[H-48]** If only `no_new_privs` is in the way, skip Landlock there and show the §7.5 note |
| ~~P0-V3~~ | ~~GitHub's API returns a SHA-256 in the asset's `digest` field (documented as "string or null"; the format isn't)~~ **[H-45] Answered:** `sha256:<64 hex digits>`, or `null` (§11.4). | ~~Unlisted plugins are pinned to the hash of the first download~~ Not needed |
| P0-V4 | ~~mpvx can export the cookies of one site through yt-dlp~~ **[H-50] Mostly answered:** it works with made-up Firefox and Chromium profiles, and filtering gives only the site's cookies. Left to try: a real profile with GNOME Keyring and KWallet, and saving a video that needs a sign-in. | ~~Firefox only, or drop the setting (§13.4)~~ Show yt-dlp's message (§10.9) |
| P0-V5 | Name lookups in the sandbox still work after switching networks | Restart network plugins when `resolv.conf` changes |
| P0-V6 | The Go MCP SDK supports revision 2026-07-28 and older clients. **[H-45]** Documented for 1.7.0 and later; still to be tried with a real older client. | Target the older revision first |
| P0-V7 | yt-dlp saves a YouTube video inside the sandbox, including the merge with `ffmpeg` | List what is missing; bind it or explain it |
| ~~P0-V8~~ | ~~A Rich Presence library reaches the real Discord through the relay, for the regular, Flatpak and Snap versions~~ | ~~Support the versions that work~~ **[H-47]** Removed |
| P0-V9 | `mpvx-plugin-launch` works where `bwrap` is installed setuid, since Landlock requires giving up setuid. **[H-45]** Only older systems: bubblewrap 0.12.0 removed setuid support. | Skip Landlock there and show the §7.5 note |

- `SchemeTable` replaces the hard-coded checks. `http`, `json` and `run_process` move to `sdk/cpp`. No change in behaviour.
- **Exit:** all existing tests pass unchanged, and `src/library.cpp` no longer mentions `gdrive`.

### Phase 1: Host and example
- Channel, supervisor, sandbox with `mpvx-plugin-launch`, player and queue methods, `--plugin-dev`, `--plugin-check`, a basic Plugins page (switch, status, log), and the chapter skipper.
- **Exit:** the example works in a real video; every misbehaviour of `fake-plugin` is survived; the sandbox tests pass, **[H-48]** also on Ubuntu 24.04 and 26.04 with the AppArmor profile.

### Phase 2: Installing
- Index, signature, installer, permissions dialog, the isolation rules (§7.4), declared settings, commands and shortcuts, updates and rollback.
- **Exit:** the example is installed from a test index, updated, rolled back and removed. A tampered file is refused at each step.

### Phase 3: MCP and media access
- `library.read` methods, `--plugin-exec`, and the MCP plugin in its own repository.
- `player.read` and `player.add_subtitles` ~~and the Discord relay~~ **[H-47]** (§10.6, §10.7).
- **Exit:** an MCP client finds a video, plays it, seeks and queues another, with the plugin's network off. A test plugin computes a file's checksum and adds a subtitle track to it. ~~Discord shows what is playing.~~ **[H-47]**

### Phase 4: Drive as a plugin, in this repository
- `RemoteStream`, `RemoteIndex`, `RemoteSource`, secrets, sign-in, `ui.page`, prompts and jobs. Drive moves to `plugins/gdrive/` and runs as a separate process, behind a build option.
- The unfinished changes to `src/cloud/service.cpp` in the working tree should be committed first.
- **Exit:** every row of §13.2 works; all applicable Drive tests pass through the protocol; §19.5 is met; the manual checks of [Google Drive Spec §12.5](https://github.com/quiet-visage/mpvx-plugin-gdrive/blob/main/docs/google-drive-spec.md) pass with real accounts.

### Phase 5: The split
- Done: `src/cloud`, the Cloud page and `MPVX_ENABLE_CLOUD` are removed, and the migration (§13.3) is live.
- Done: Drive has its own repository (I-84). ~~It is bundled.~~ (I-83)
- Open: the first release, and its place on the list.
- **Exit:** a profile from the last release is upgraded without signing in again and loses nothing, and going back to that release works.

### Phase 6: Android
- `InProcessTransport` on the device, Android host services, Drive linked into the app. Together with Phase 3 of the [Android Port Spec](android-port-spec.md), whose §7 is updated to match.
- **Exit:** sign in, browse and stream on the reference phone.

---

## 21. Open Questions

1. ~~Should the bundled Drive plugin run without isolation where `bwrap` doesn't work?~~ **[H-49] Closed by the owner, 2026-12-22:** yes, with a visible note (§7.4).
2. ~~Browser cookies for Save to Drive.~~ **[H-50] Closed by the owner, 2026-12-22:** any browser (§10.9).
3. ~~Who signs the index?~~ **[H-51] Closed by the owner, 2026-12-22:** the owner, by hand, with a key kept offline. Not in CI, because then anyone who takes over the repository could also sign.
4. ~~Look of the Drive pages.~~ **[H-51] Closed by the owner, 2026-12-22:** accounts, setup steps and the save dialog become generic pages and forms (§10.4). Losing some custom layout is accepted.

---

## 22. Future Work

1. Raw byte streams for sources without a URL (§8.4).
2. Server addresses entered by the user as allowed stream hosts, for Jellyfin, WebDAV and similar.
3. Playlists on Drive ([Playlists & Queue Spec §10](playlists-queue-spec.md)), as a plugin storage method.
4. System-call filter, and memory and CPU limits.
5. Limiting `network` to declared servers through a proxy run by mpvx.
6. Stopping idle plugins.
7. Automatic updates for official plugins.
8. SDKs for Python and Go, if authors ask for them.
9. ~~Discord Rich Presence as a community plugin, using the `discord` permission.~~ **[H-47]** Not planned.
10. A `gpu` permission, for local speech recognition and similar. It needs its own review, because graphics drivers expose much more of the system than the rest of the sandbox does.
11. **[H-46]** Landlock and seccomp as a fallback on Linux 7.1 or later, where `bwrap` is missing or blocked. It needs another way to end programs a plugin leaves behind (§2.4).

---

## 23. Hardening Change Log

Reviewed 2026-12-22 against the code in this repository, the installed versions, live probes and official documentation. No requirement was removed. Wrong statements are struck through; where only wording was extended, the new part follows the tag. Each line is tagged **[H-n]** where it applies.

| Tag | Section | What changed | Why |
| :--- | :--- | :--- | :--- |
| H-1 | Header | Recommended bubblewrap version | Sandbox escape CVE-2026-87766 in versions before 0.12.0. First written as a minimum, relaxed by H-46. |
| H-2 | §2, §2.2 | The evidence comes from a Toolbx container | The `resolv.conf` target is specific to it; no probe ran on a plain system |
| H-3 | §2.1 | Three glaze results added | Dropped messages and an unreadable `"result": null` |
| H-4 | §2.2 | Four process and libcurl results added | Surviving plugins, leaked descriptors, `SIGPIPE`, leaked headers |
| H-6 (no H-5) | §3.3 | Invariant 4 enforced by the launcher; invariants 5–7 added | mpvx could be killed by a dying plugin, or block while quitting |
| H-7 | §3.4, §4.2 | `roots` address forms | The draft's own `gdrive://…/root` didn't match its rule |
| H-8 | §3.4 | `.` and `..` refused as IDs | **Corrected:** the draft said this pattern couldn't change a path |
| H-9 | §3.4 | Scheme grammar, reserved names, `history_key` prefix, built-in Drive rule | A plugin could overwrite other history entries |
| H-10 | §4.2 | Manifest limits and grammar | Not testable before |
| H-11 | §5.1 | One object per line, end of file, invalid text | Undefined |
| H-12 | §5.2 | IDs, `params`, replies, 64 open requests | Undefined, or against JSON-RPC |
| H-13 | §5.3 | Cutting `user_message` | Undefined |
| H-14 | §5.4 | Version mismatch, `subscribe`, events without a value | Undefined; the example would crash |
| H-15 | §5.5 | What deadlines cover; `player.read` outside the 1 MiB queue | **Corrected:** one read reply was larger than the queue |
| H-16 | §5.6 | `player.file` without a file; clock formula; link to the full schemas | **Corrected:** `params: null` isn't allowed; the formula ran while paused and mixed units |
| H-17 | §6.1 | Complete state table | Many combinations were undefined, for example turning off a plugin in `Backoff` |
| H-18 | §6.3 | Backoff ends at 8 s | **Corrected:** 60 s can't be reached |
| H-19 | §6.4 | Stopping while starting | Contradicted §5.4 |
| H-20 | §7.1, §7.5 | Launcher steps, `HOME`, missing runtime folder, left-over folders, nested mounts, asking for Landlock support | See H-4; **corrected:** a new kernel doesn't mean Landlock is on |
| H-21 | §7.2 | Hosts named in the dialog | Data can leave without `network` |
| H-22 | §7.3 | Which paths can be granted; no manifest default | A plugin could grant itself the home folder, or edit `plugins.json` |
| H-23 | §7.4 | How isolation is checked; Ubuntu | The simple check could pass where the real command fails |
| H-24 | §8.1 | When opening fails | Undefined |
| H-25 | §8.2 | Headers, redirects, URLs, test switch | **Corrected:** protecting only `Authorization` leaks other keys; line breaks got around the header rule; tests were impossible |
| H-26 | §8.3 | Shared renewals, limits, status codes, suspend | Undefined |
| H-27 | §9.1 | `add`, `forget`, relation to `library.roots` | §13.2 needs a plugin to add folders, and no message did |
| H-28 | §9.2 | Whole pages, repeats, long names, silence, pages without a sync | **Corrected:** one long name failed the whole library; a new upload wouldn't have appeared |
| H-29 | §10.1 | Keys, missing entries, locked keyring | Undefined |
| H-30 | §10.2 | Needs a user action; checks on the URL | A plugin could open browser tabs at any time |
| H-31 | §10.3 | Limits that match the TOML reader | Values over 4 KiB couldn't be read back |
| H-32 | §10.4 | Shortcut key format; closing dialogs; limits | **Corrected:** two plugins could share a key |
| H-33, H-34 | §10.6, §10.7 | Exact limits; subtitle title and language | Undefined; `add_subtitle_file` has no such parameters |
| H-35 | §10.8 | Removed with Discord support | See H-47 |
| H-36 | §11.3 | Address, limits, signature format, mismatched pair | Undefined |
| H-37 | §11.4 | Enforcing the limits; choosing a file; digest; rate limit | `tar` has no limits; a release can have many files |
| H-38 | §12.1 | Two more status texts | Missing states |
| H-39 | §13.3 | Secrets file, copied instead of moved, autostart, lock | **Corrected:** contradicted goal 4 and the promise that going back works |
| H-40 | §13.4 | JavaScript runtime; cookie export | YouTube fails without a runtime; yt-dlp can't filter cookies |
| H-41 | §14 | How `--plugin-exec` runs, exits and fails; SDK version | The bridge would have died with a thread of the client |
| H-42 | §15 | Two more rules the example relies on | See H-14 |
| H-43 | §16 | Options and exit codes | Undefined |
| H-44, H-45 | §19.1, §20 | Test inputs; status of the Phase 0 checks | V3 answered, V6 documented |
| H-46 | §2.4, §7.1, §22, §26, §28.1, §29 | Question 5 closed; other sandbox tools compared; one test and E-81 added | Owner's decision after reading the full advisory and testing Landlock on its own |
| H-47 | §1.3, §2.2, §3.2, §7, §10.8, §18–§20, §22, §24, §25, §27–§29 | Discord support removed, with its permission, relay, checks P0-V8 and P0-V10, and question 6. Facts and notes about Discord that hardening had added are deleted, not struck through. | Owner's decision, 2026-12-22: it was only an example |
| H-48 | Header, §2.4, §7.4, §16, §20, §21, §24–§26 | AppArmor profile for the launcher; packages require `bubblewrap` instead of recommending it | **Corrected** after reading Ubuntu's packages: 24.04 has no active profile for `bwrap`, and Flatpak works because it brings its own. Owner's decision, 2026-12-22 |
| H-49 | §1.3, §7.4, §21, §26 | Plugins that ship with mpvx run without isolation where it doesn't work | Owner's decision, 2026-12-22 |
| H-50 | §7.2, §10.9, §13.3, §13.4, §20, §21, §24–§29 | Browser sign-ins for any browser, read by mpvx and limited to one site | Owner's decision, 2026-12-22. **Corrected:** H-40 expected the complete set to need a file |
| H-51 | §11.3, §17, §21, §29 | Questions 3, 4 and 7 closed as written | Owner's decision, 2026-12-22 |

---

## 24. Verified Facts

All sources were checked on 2026-12-22. "Undated" pages are marked as a staleness risk. *Probe* means it was run on the development machine during this review.

### 24.1 This Repository and the Installed Versions

| Claim | Status | Source | Version | Notes |
| :--- | :--- | :--- | :--- | :--- |
| `AppPorts::source_factory` and `register_protocols` exist | Verified | `src/app/app_run.hpp` | working tree | |
| 20 `gdrive` lines in `src/library.cpp`, 12 `MPVX_HAS_CLOUD` lines in `app_run.cpp`, 69 Drive test cases | Verified | search | working tree | 20 without comment lines. `app_run.cpp` and `cloud_controller.cpp` have `gdrive://` checks of their own that §2.3 doesn't list. |
| Drive addresses have a `file` and a `folder` form | **Corrected** | `include/mpvx/cloud_uri.hpp` | working tree | Five forms (H-7) |
| Unknown tables are kept; one table level; names up to 64 bytes | Verified | `src/schema.hpp`, `src/toml_subset.hpp` | working tree | Also: strings up to 4 KiB, lists up to 64 entries, file up to 256 KiB |
| Unknown shortcuts in `[keybinds]` are kept | Verified | `src/schema.hpp` | working tree | |
| `Player::add_subtitle_file` can load a subtitle with a title | **Corrected** | `src/player.cpp` | working tree | Only a path and `select` (H-34) |
| Opening a Drive file can block mpv for 10 s | Verified | `src/cloud/service.cpp` | working tree | The new design doesn't make this worse |
| mpvx survives writing to a dead child | **Corrected** | probe, search | working tree | Nothing handles `SIGPIPE` (H-6) |
| Secrets are in the keyring or in `cloud-secrets.json` | Verified | `src/cloud/secret_store.cpp` | working tree | The draft's migration covered only the first |
| Finished uploads are indexed at once | Verified | `src/cloud/service.cpp` (`on_uploaded`) | working tree | H-28 |
| mpv refuses a protocol name twice, and names it has itself | Verified | `stream_cb.h`; probe | mpv 0.41.0 | "invalid parameter" for both |
| Stream callbacks must not call mpv on the same handle; `cancel_fn` exists only after opening | Verified | `stream_cb.h` | API 2.5 | mpv calls this interface "not stable yet" |
| glaze ignores unknown keys and rejects malformed input | Verified | probe | 9.1.0 | |
| glaze rejects anything that isn't one valid object | **Corrected** | probe | 9.1.0 | Not by default (H-3) |

### 24.2 Processes and Sandbox

| Claim | Status | Source | Version | Doc date | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `SIGTERM` to `bwrap` never reaches the plugin; `SIGKILL` ends a detached grandchild | Verified | probe | 0.13.1 | – | |
| The death signal belongs to the thread that started the process | Verified | [PR_SET_PDEATHSIG](https://man7.org/linux/man-pages/man2/PR_SET_PDEATHSIG.2const.html); probe | man-pages 6.20 | undated | No signal if the parent is already gone (H-4) |
| `--unshare-all`, `--share-net`, `--new-session`, `--clearenv` do what §7.1 says | Verified | [bwrap.xml](https://raw.githubusercontent.com/containers/bubblewrap/main/bwrap.xml); probe | main | undated | |
| Inherited descriptors reach the plugin | Verified | probe | 0.13.1 | – | The manual doesn't mention it |
| setuid `bwrap` | **Corrected** | [releases](https://github.com/containers/bubblewrap/releases) | 0.12.0 | Aug 2026 | Deprecated in 0.11.2, removed in 0.12.0 |
| Versions before 0.12.0 have a sandbox escape | Verified | [GHSA-pxhw-h44j-8pfx](https://github.com/containers/bubblewrap/security/advisories/GHSA-pxhw-h44j-8pfx) | < 0.12.0 | 2026-08-26 | CVE-2026-87766, rated 8.8. "This happens during setup of the sandbox, before anything is running" and only for files created on content the attacker controls |
| **[H-46]** Landlock can block Unix sockets with a path | Verified | [kernel documentation](https://docs.kernel.org/userspace-api/landlock.html); probe | ABI 9, Linux 7.1 | Nov 2026 | The session D-Bus was reachable without this rule and blocked with it |
| Distributions have the fix | **Corrected** | [Ubuntu](https://ubuntu.com/security/cves/CVE-2026-87766.json), [Debian](https://security-tracker.debian.org/tracker/CVE-2026-87766) | – | live | Debian 12 and 13: yes. **Ubuntu 22.04, 24.04 and 26.04: "needed"**. Ubuntu published a fix and withdrew it on 2026-09-17, because it broke Flatpak (package changelogs, 0.9.0-1ubuntu0.3 and 0.11.1-1ubuntu0.3) |
| The abstract-socket scope needs Linux 6.12 | Verified | [landlock(7)](https://man7.org/linux/man-pages/man7/landlock.7.html); probe | ABI 6 | 2026-09-11 | |
| Landlock can be missing on a newer kernel | Verified | [kernel documentation](https://docs.kernel.org/userspace-api/landlock.html) | 7.4 | Nov 2026 | `ENOSYS`, `EOPNOTSUPP` |
| `bwrap` works after setting only that scope | Verified | probe | ABI 11, kernel 7.3.6 | – | Not found in the documentation |
| The §7.1 command works on Ubuntu | **Unverified** | [24.04 notes](https://documentation.ubuntu.com/release-notes/24.04/), [profile](https://gitlab.com/apparmor/apparmor/-/raw/master/profiles/apparmor/profiles/extras/bwrap-userns-restrict), [forum](https://discourse.ubuntu.com/t/ubuntu-26-04-lts-apparmor-sandbox-compatibility-affecting-ai-coding-agents-a-broader-security-and-development-concern/92848) | 24.04, 26.04 | Dec 2026 | P0-V2 |
| **[H-48]** Ubuntu restricts user namespaces by default | Verified | `apparmor` packages, `10-apparmor.conf` | 24.04 (4.0.1), 26.04 (5.0.2) | live | `kernel.apparmor_restrict_unprivileged_userns = 1` |
| **[H-48]** Flatpak works there because of its own profile | Verified | same, `/etc/apparmor.d/flatpak` | 24.04, 26.04 | live | `flags=(unconfined)` with `userns,`. Flatpak uses the system's `bubblewrap` package |
| **[H-48]** `bwrap` has an active profile of its own | **Corrected** | same, and `apparmor-profiles` | 24.04, 26.04 | live | 26.04: yes. 24.04: only as an example in `extra-profiles` |
| **[H-48]** The profile in §16 is enough | **Unverified** | – | 24.04, 26.04 | – | Modelled on Flatpak's. P0-V2 |
| `ffmpeg` and yt-dlp start in the sandbox | Verified | probe | 9.0.2, 2026.10.21 | – | yt-dlp reports "JS runtimes: none" |

### 24.3 Protocols and Services

| Claim | Status | Source | Version | Doc date | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `params` can be `null` | **Corrected** | [JSON-RPC 2.0](https://www.jsonrpc.org/specification) | 2.0 | 2013-01-04 | "MUST be provided as a Structured value" |
| `-32001` to `-32006` are free to use | Verified | same | 2.0 | 2013-01-04 | In the range for implementation-defined server errors |
| Notifications are never answered; unreadable messages are answered with `id: null` | Verified | same | 2.0 | 2013-01-04 | |
| MCP: the client starts the server | Verified | [stdio](https://modelcontextprotocol.io/specification/2026-07-28/basic/transports/stdio.md) | 2026-07-28 | undated | The [current](https://modelcontextprotocol.io/specification/versioning) revision |
| MCP: `initialize` was removed | Verified | [changelog](https://modelcontextprotocol.io/specification/2026-07-28/changelog.md) | 2026-07-28 | undated | Servers must implement `server/discover` instead |
| The Go SDK supports old and new clients | Verified | [README](https://github.com/modelcontextprotocol/go-sdk) | ≥ 1.7.0 | live | Back to 2024-11-05 |
| Tool annotations are only hints | **Unverified** | [schema](https://modelcontextprotocol.io/specification/2026-07-28/schema.md) | 2026-07-28 | undated | Read only in summary. Nothing depends on it. |
| `digest` is a SHA-256 | Verified | [REST](https://docs.github.com/en/rest/releases/releases), [changelog](https://github.blog/changelog/2025-06-03-releases-now-expose-digests-for-release-assets/), live answer | 2026-03-10 | 2025-06-03 | The documentation doesn't give the format; seen as `sha256:<hex>`. `null` on a file from 2023. |
| "Latest" excludes drafts and prereleases, sorted by commit date | Verified | [REST](https://docs.github.com/en/rest/releases/releases) | 2026-03-10 | undated | |
| Files and tags of immutable releases can't change | Verified | [immutable releases](https://docs.github.com/en/code-security/concepts/supply-chain-security/immutable-releases) | – | undated | Only for releases made after turning it on. The release itself can be deleted. |
| 60 requests per hour without signing in | Verified | [rate limits](https://docs.github.com/en/rest/using-the-rest-api/rate-limits-for-the-rest-api); live answer | – | undated | |
| A repository keeps its numeric ID when renamed | **Unverified** | [renaming](https://docs.github.com/en/repositories/creating-and-managing-repositories/renaming-a-repository) | – | undated | Not documented. Question 9 |
| Downloads redirect to another host | Verified | live answer | – | – | `release-assets.githubusercontent.com`; undocumented, so the installer accepts `*.githubusercontent.com` |
| Google still allows `127.0.0.1` redirects for desktop apps | Verified | [native apps](https://developers.google.com/identity/protocols/oauth2/native-app), [migration](https://developers.google.com/identity/protocols/oauth2/resources/loopback-migration) | – | undated | Not for Android clients |
| Drive's `downloadQuotaExceeded` and `cannotDownloadAbusiveFile` | **Unverified** | [errors](https://developers.google.com/workspace/drive/api/guides/handle-errors) | v3 | undated | Not on Google's error page. Existing behaviour, tested only against `fake_google`. |
| `Authorization` isn't sent to another host | Verified | [CURLOPT_HTTPHEADER](https://curl.se/libcurl/c/CURLOPT_HTTPHEADER.html); probe | ≥ 7.58 | undated | `Cookie` since 7.64; all other headers **are** sent |
| yt-dlp needs a JavaScript runtime for YouTube | Verified | [EJS](https://github.com/yt-dlp/yt-dlp/wiki/EJS) | – | 2026-07-12 | Only `deno` is on by default |
| yt-dlp can export the cookies of one site | **Corrected** | [FAQ](https://github.com/yt-dlp/yt-dlp/wiki/FAQ) | – | 2025-11-18 | "for ALL sites". Older than 12 months: staleness risk |
| **[H-50]** yt-dlp exports cookies without a URL, into a `memfd`, for Firefox and Chromium | Verified | probe with made-up profiles | 2026.10.21 | – | Exit code 2. An empty `memfd` is refused, one with the header line works. Chromium was tried with `basictext` encryption, not with a keyring. |
| **[H-50]** Supported on Linux: Brave, Chrome, Chromium, Edge, Firefox, Opera, Vivaldi, Whale; a profile folder can be given | Verified | `yt-dlp --help`, `yt_dlp/cookies.py` | 2026.10.21 | – | Flatpak and Snap folders are searched only for Firefox |
| **[H-50]** libpsl finds the registrable domain | Verified | probe | 0.23.1 | – | Wrong for IP addresses (`0.1`) |
| `sub-add <url> [<flags> [<title> [<lang>]]]` | Verified | [input.rst](https://raw.githubusercontent.com/mpv-player/mpv/master/DOCS/man/input.rst) | master | live | Not checked for 0.41.0 separately |
| Android 10 forbids running programs from the app's folder | Verified | [behaviour changes](https://developer.android.com/about/versions/10/behavior-changes-10) | target API ≥ 29 | undated | |

---

## 25. Dependency Risk

**Top risks:**
1. **bubblewrap on Ubuntu.** ~~It isn't known whether §7.1 works with default settings (P0-V2).~~ **[H-48]** 24.04 is expected to block §7.1 without the AppArmor profile in §16. Whether the profile is enough must be tried (P0-V2). ~~All supported LTS versions are still open to CVE-2026-87766. Question 5.~~ **[H-46]** The LTS versions also still have CVE-2026-87766, which §7.1 doesn't trigger.
2. **Google Drive quotas.** Google's [release notes](https://developers.google.com/workspace/drive/release-notes) of 2026-11-24 announce billing from **2027-04-01**, and that projects on the Standard Tier can't ask for more quota. Users bring their own project, so this affects each of them. The code already backs off on quota errors. Check the published limits against a 100 000-item sync before Phase 4.

| Dependency | Installed | Latest | Supported? | Deprecated or ending | Changes since | Staleness risk? |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| bubblewrap | 0.13.1 | 0.13.1 (2026-10-14) | Yes | setuid removed in 0.12.0 | – | No. **Other distributions are older.** |
| Landlock | ABI 11 | ABI 12 | Yes | – | – | No |
| glaze | 9.1.0 | 9.1.0 (2026-10-28) | Yes | – | – | No |
| **[H-50]** libpsl | 0.23.1 | 0.23.3 (2026-08-14) | Not checked | Not checked | Not checked | New direct dependency, Linux only. libcurl already uses it here. |
| libcurl | 8.21.0 | 8.24.0 (2026-12-09) | Yes | – | curl's [table](https://curl.se/docs/security.html) lists 50 known problems in 8.21.0, for example CVE-2026-86413 (credentials sent to a redirected host) | **Yes:** update. Whether Fedora fixed them in its package wasn't checked. |
| OpenSSL | 4.0.3 | 4.1.1 (2026-12-01) | Not checked | Not checked | Not checked | Ed25519 worked in the draft's probe |
| libmpv | 0.41.0 | 0.42.0 (2026-11-05) | Yes | – | Certificates are checked by default | `stream_cb.h`: "not stable yet" |
| Slint | 1.19.0 | 1.19.1 (2026-11-24) | Yes | – | Not checked | No |
| yt-dlp | 2026.10.21 | 2026.12.12 | Yes | Python 3.10 dropped | Needs Python 3.11 | **Yes:** sites change often |
| MCP Go SDK | not yet used | 1.9.1 (2026-12-07) | Yes | Roots, sampling and logging deprecated | – | No |
| GitHub REST API | not yet used | 2026-03-10 | Yes | 2022-11-28 ends 2028-03-10 | – | Send `X-GitHub-Api-Version: 2026-03-10` |

### 25.1 How Each Service Is Used

| | GitHub (index, installer) | Remote streams (`http`) | MCP bridge |
| :--- | :--- | :--- | :--- |
| **Sign-in** | None | The plugin's headers, in memory only | None; the folder's `0700` mode |
| **401, 403** | 403: rate limit, or "not found or private" | `source.renew` | – |
| **429** | Wait for `x-ratelimit-reset` or `Retry-After`; no automatic retry | `source.renew` with `retry_after_s` | – |
| **Retried by mpvx** | Nothing, except one more try for a mismatched index pair | Network errors and `5xx`, 0.25–4 s apart, 30 s in total | The next socket |
| **Safe to repeat?** | Yes, only reads | Yes, only reads | Depends on the tool |
| **Timeouts** | Connect 10 s; index 15 s; download 30 s without data | Connect 10 s; 30 s without data | Connect 2 s |
| **Paging, webhooks, batches** | None used | None | None |
| **Formats** | IDs are integers; times are UTC, RFC 3339 | Sizes in bytes, up to 2⁶³ − 1 | JSON lines |

---

## 26. Edge Cases (Hardening)

These add to §18. "Source" names the section that decides, or *new* if the behaviour was chosen during hardening.

| ID | Area | Input or condition | Expected behaviour | Source |
| :--- | :--- | :--- | :--- | :--- |
| E-01 | Framing | Line of exactly 4 194 304 bytes, without the newline | Accepted | §5.1 |
| E-02 | Framing | One byte more, or that many bytes without a newline | Plugin is stopped; counts as a failure | §5.1 |
| E-03 | Framing | `{"method":"a"} x`, or two objects on one line | `-32700` with `id: null`; neither is processed | H-11 |
| E-04 | Framing | Empty line; only spaces; `\r\n` at the end | Ignored; ignored; accepted | H-11 |
| E-05 | Framing | 9 broken lines within 60 s, then the 10th | Nine error replies; the plugin is stopped at the 10th | §5.1 |
| E-06 | Framing | 9 broken lines, then the 10th after 60 s from the first | Keeps running | §5.1 |
| E-07 | Framing | `[1]`, `hello`, a byte-order mark before `{` | Log lines; no reply, no failure | H-11 |
| E-08 | Messages | `{}` | `-32600`, `id: null` | §5.1 |
| E-09 | Messages | `id`: `null`, `1.5`, `true`, `-1`, 2⁵³, 65-byte string | `-32600` | H-12 |
| E-10 | Messages | `"params": null`; `"params": []` | `-32600`; `-32602` | H-12 |
| E-11 | Messages | `"result": null` as the reply to `shutdown` | Success | H-12 |
| E-12 | Messages | Repeated key | The last one wins; not an error | *new* |
| E-13 | Messages | Unknown method with an ID; without one | `-32601`; ignored | §5.2 |
| E-14 | Messages | `library.page` as a notification | Ignored and logged | §5.2 |
| E-15 | Messages | `cancel` for an unknown or finished request | Ignored | *new* |
| E-16 | Messages | `cancel` and the reply cross | The reply that was sent stands; exactly one reply | §5.2 |
| E-17 | Numbers | `NaN`, `1e999`, `"5"` for a number | `-32602` for a request | *new* |
| E-18 | Permissions | Request without its permission; notification without it | `-32001` with `data.permission`; ignored and logged | §5.3 |
| E-19 | Permissions | Unknown method and missing permission | `-32601` first | *new* |
| E-20 | Handshake | Reply after 4.9 s; after 5.1 s | `Ready`; failure | §5.5 |
| E-21 | Handshake | Error as the reply to `initialize` | Failure, like an exit | *new* |
| E-22 | Player | `player.seek` with both `to` and `by`, or neither | `-32602` | H-16 |
| E-23 | Player | `to` below 0 or past the end | Limited to 0 and the duration | *new* |
| E-24 | Player | Any command when nothing is open, without `load`; with an old `load` | `not_now`; `stale` | §5.3 |
| E-25 | Player | `set_volume` below 0; above the configured maximum | `-32602`; set to the maximum | *new* |
| E-26 | Player | `set_speed` outside 0.25–4.0 | `-32602` | *new*, from `PlaybackConfig::speed` |
| E-27 | Player | `set_track` with an unknown ID; with `id: null` | `not_found`; the track is turned off | *new* |
| E-28 | Player | `player.open` with an unknown `item`; both `item` and `uri` | `not_found`; `-32602` | H-16 |
| E-29 | Player | `uri` that isn't an absolute path, `http(s)`, or a known scheme (for example `fd://3`, `edl://…`) | `-32602`, also with `player.open_uri` | *new* |
| E-30 | Player | `player.ytdl` for a local file | `not_found` | *new* |
| E-31 | Library | `limit` missing; 0 or less; above 500 | 50; `-32602`; 500 | *new* |
| E-32 | Library | `cursor` from an older library state | The next items by position, or an empty page; never an error | *new* |
| E-33 | Library | `library.search` with an empty query | Empty list | *new* |
| E-34 | Queue | `queue.remove` where `index` and `item` don't match; the current entry | `stale`; `not_now` | `PlaybackQueue::remove_at` |
| E-35 | Queue | Queue already has 10 000 entries | `not_now` | `kMaxQueueItems` |
| E-36 | Schemes | `gdrive://a/file/..`, `gdrive://a/file/`, 257-character ID | Not recognized | H-8 |
| E-37 | Schemes | Scheme `https`, `file`, `gdrive` claimed by another plugin | Can't be enabled; the message says who has it | §3.4 |
| E-38 | Schemes | `history_key` of `file:{id}` for scheme `foo` | The manifest is invalid | H-9 |
| E-39 | Manifest | 262 144 bytes; one more | Accepted; refused | §4.2 |
| E-40 | Manifest | ID of 1, 2, 32, 33 characters; `mpvx-x` | Refused, accepted, accepted, refused; refused | §4.2 |
| E-41 | Manifest | `run.entry`: `/bin/sh`, `../x`, a symlink, a missing file | Refused | §4.2 |
| E-42 | Manifest | `stream_hosts`: `*`, `*.com`, `a.*.com`, `127.0.0.1`, `localhost`, `a.com:8443` | Refused | §4.2 |
| E-43 | Grants | `/`, the home folder, its parent, `~/.local/state/mpvx`, a symlink to any of them | Refused with the reason | H-22 |
| E-44 | Grants | Folder deleted since it was chosen | Plugin starts; the setting is `""` | H-22 |
| E-45 | Streams | Host `EXAMPLE.com` for `example.com`; `evil-example.com` or `example.com.evil.org` for `*.example.com` | Accepted; refused | H-25 |
| E-46 | Streams | Header value with `\r\n`, `\n` or NUL | The whole reply is refused; no request is sent | H-25 |
| E-47 | Streams | Redirect to an allowed other host; to one not listed; to `http` | Followed without the plugin's headers; stopped; stopped | H-25 |
| E-48 | Streams | 6th redirect | Stopped | H-25 |
| E-49 | Streams | Both `http` and `retry_after_ms`, or neither | Treated as an error reply | *new* |
| E-50 | Streams | The new address reports a different size | "The file changed"; stops | H-26 |
| E-51 | Streams | User seeks while a renewal is waiting | The seek uses the same renewal; no second request | H-26 |
| E-52 | Streams | mpvx quits while `source.open` waits | `open` returns within 100 ms | H-6 |
| E-53 | Mirror | Same page twice; `remove` of an unknown ID | Same tree; ignored | H-28 |
| E-54 | Mirror | One invalid node among 1 000 | Nothing from the page is applied; `-32602` names the ID | H-28 |
| E-55 | Mirror | A folder that is its own ancestor; 9 shortcuts in a row | Walking ends; not followed further | H-28, §9.1 |
| E-56 | Mirror | Plugin dies after some pages of a `reset` | The old tree stays; the next sync uses the old cursor | §9.2 |
| E-57 | Mirror | 500 000 nodes; one more | Accepted; `-32602` and the banner | §9.2 |
| E-58 | Mirror | Two mpvx windows save the mirror | Each writes a complete file; the last one stays. Never a mix. | *new* |
| E-59 | Mirror | `library.page` for a space without a root | `-32602` | *new* |
| E-60 | Prompts | `ui.form` after `command.run` was answered; while cancelled | `not_now`; the dialog closes with `cancelled` | §10.4 |
| E-61 | Sign-in | URL without `state`, with two, or with another `redirect_uri` | `-32602`; no browser | H-30 |
| E-62 | Sign-in | Second sign-in while one is open, from any plugin | `not_now` | H-30 |
| E-63 | Secrets | 65th entry; value of 16 384 bytes; one more | `not_now`; accepted; `-32602` | §10.1 |
| E-64 | Secrets | A key with `/`, or another plugin's name in it | `-32602`; just a name in the plugin's own list | §10.1 |
| E-65 | Jobs | 201st job; `done` above `total`; unknown `state` | `not_now`; shown as full; `-32602` | §10.5 |
| E-66 | Subtitles | `format` not in the list; empty `text`; title with `/` | `-32602`; `-32602`; no effect on the file name | §10.7 |
| E-67 | Read | `offset` at the size; past it | `data: ""` with the right `size`, both | H-33 |
| E-68 | Index | Same `serial`; lower; signed with the second key; not signed | Accepted; refused; accepted; refused | §11.3 |
| E-69 | Index | 29 and 31 days past `expires` | No warning; warning when installing | §11.3 |
| E-70 | Index | A revoked version is bundled | Blocked too, with a notice | *new* |
| E-71 | Install | Archive with `../x`, a symlink, a hard link, a device | Refused; staging folder deleted | H-37 |
| E-72 | Install | Small archive that unpacks to more than 200 MiB, as one file or many | Stopped; staging folder deleted | H-37 |
| E-73 | Install | Same version installed twice, or by two windows at once | The second does nothing | *new* |
| E-74 | Update | Bundled 1.2.0, installed 1.1.0 | 1.2.0 runs | §11.2 |
| E-75 | Files | `plugins.json` is damaged | Renamed to `plugins.json.bad`. Bundled plugins work. Others are `Blocked` until approved again. | *new* |
| E-76 | Files | `plugins.json` is damaged and an unlisted plugin ran without isolation | The override is lost; it doesn't run | *new* |
| E-77 | Migration | `[cloud] enabled = false` | ~~Drive stays off and no process starts~~ Nothing starts without the plugin, and whoever installs it wants it on (I-83) | §13.3 |
| E-78 | Migration | Only the secrets file exists; the keyring is locked | Copied from the file; postponed | H-39 |
| E-79 | Command line | `mpvx --plugin-exec mcp` while the plugin is off | Message on stderr, nothing on stdout, exit code 3 | H-41 |
| E-80 | Process | mpvx is killed 0–2 ms after starting a plugin | The plugin ends too | H-20 |
| E-81 | Sandbox | `bwrap` 0.11.1; 0.12.0; a version that can't be read | Plugins run and the note is shown; no note; plugins run and the note is shown | H-46 |
| E-82 | Sandbox | The check fails, Ubuntu's restriction is on, the profile isn't in `/etc/apparmor.d` | `Blocked`, with the one-time commands and **Copy** | H-48 |
| E-83 | Sandbox | The same, but the profile is there | `Blocked`, with the text `bwrap` printed and no commands | H-48 |
| E-84 | Sandbox | `bwrap` was removed after installing mpvx | mpvx starts; plugins are `Blocked` with "Install bubblewrap" | H-48 |
| E-85 | Sandbox | The check fails; Drive is turned on and used | ~~Drive runs~~ `Blocked` like any other, with an override (I-83) | H-49 |
| E-86 | Sandbox | The same for an unlisted plugin whose ID is `gdrive` | `Blocked` | H-49 |
| E-87 | Cookies | URL host `127.0.0.1`, `localhost`, `co.uk`; scheme `file` | `-32602`; yt-dlp isn't started | H-50 |
| E-88 | Cookies | Cookies for `.youtube.com`, `accounts.youtube.com`, `.google.com`, `notyoutube.com`, `youtube.com.evil.org`; site `youtube.com` | Only the first two | H-50 |
| E-89 | Cookies | New site while no `command.run` is unanswered; approved site at the same moment | `not_now`; the cookies | H-50 |
| E-90 | Cookies | Approval removed while a transfer waits | `not_now`; the transfer continues without cookies | H-50 |
| E-91 | Cookies | Approved with Firefox, then the browser is changed to Brave | Asks again | H-50 |
| E-92 | Cookies | `other_chromium` without `profile`, or with a folder that has no cookies | `unavailable` with the reason | H-50 |
| E-93 | Cookies | ~~A plugin from the index~~ An unlisted plugin (I-83) asks for `browser_cookies` | `Blocked`, with a message | H-50 |
| E-94 | Queue | `player.play` without `load` while nothing is open; also with an empty queue | The current entry is opened again; `not_now` | I-86 |
| E-95 | Queue | `player.next` at the end, `player.previous` at the first entry with nothing open | `not_now` | I-86 |
| E-96 | Queue | `queue.play` where `index` and `item` don't match; the current entry | `stale`; it goes on | I-86 |
| E-97 | Queue | `queue.clear` while the list of the folder is still being made | The list is dropped | I-88 |
| E-98 | Playlists | `playlists.play` of a video whose file is gone; nothing can be played; a playlist that was deleted | `not_found` | I-87 |
| E-99 | Playlists | `playlists.remove` or `playlists.move` where `index` and `item` don't match | `stale` | I-89 |
| E-100 | Playlists | `playlists.create` or `playlists.add` with an unknown item or a folder; more than 10 000 videos in a playlist | `not_found`; `not_now`. Nothing is added. | I-89 |
| E-101 | Playlists | Changing a playlist of a newer format | `not_now` | [Playlists & Queue Spec §5.2](playlists-queue-spec.md) |
| E-102 | Playlists | `playlists.restore` after the user's **Undo**; of an unknown or purged playlist | Nothing happens; `not_found` | I-89 |
| E-103 | History | `library.set_watched` with the open video, unless it is marked so already | `not_now`. None of the videos is marked. | I-90 |
| E-104 | History | `library.set_watched` with an unknown item or a folder; with a video that is marked so already | `not_found`, and none is marked; that video is skipped | I-90 |
| E-105 | Player | `player.set_fullscreen` while nothing is open; while a file is still opening; from the library or the mini player | Turning it on is `not_now`, turning it off works; it works; the player comes to the front first | I-91 |

---

## 27. Interface Stubs

These headers are what tests compile against. They were checked together with `g++ 16.2.1 -std=c++26 -freflection -fsyntax-only -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror` against this repository's headers.

Until implemented, each function returns the value that says "nothing": functions with a `Result` return `Internal` with the message `not implemented`; `parse_manifest` returns `{"", "not implemented"}`; functions with an `InstallError` return `BadIndex`, `BadArchive` or `NoMatchingAsset`; `check_grant` returns `NotAbsolute`; the rest return `false`, `0`, `""` or empty (see the traps in §28.3). The `Supervisor` stub stays in `Stopped`.

### 27.1 `include/mpvx/remote_uri.hpp`

```cpp
// include/mpvx/remote_uri.hpp
#pragma once
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx {

struct SchemeRule {
    std::string scheme;              // "gdrive"
    std::string file;                // "gdrive://{space}/file/{id}"
    std::string folder;              // "gdrive://{space}/folder/{id}"
    std::vector<std::string> roots;  // library-root forms other than `folder`
    std::string history_key;         // "gdrive:{id}"; must start with "<scheme>:"
    std::string owner;               // plugin id
    friend bool operator==(const SchemeRule&, const SchemeRule&) = default;
};

enum class RemoteUriKind : uint8_t { File, Folder, Root };
struct RemoteUri {
    RemoteUriKind kind{RemoteUriKind::Root};
    std::string scheme;
    std::string space;
    std::string id;  // empty for a root form without {id}
    friend bool operator==(const RemoteUri&, const RemoteUri&) = default;
};

enum class SchemeError : uint8_t { BadScheme, Reserved, Taken, BadTemplate, BadHistoryKey };

class SchemeTable {
public:
    [[nodiscard]] static SchemeTable builtin();  // holds the gdrive rule, owner "gdrive"
    std::expected<void, SchemeError> add(SchemeRule rule);
    [[nodiscard]] bool known_scheme(std::string_view uri) const noexcept;
    [[nodiscard]] std::optional<RemoteUri> parse(std::string_view uri) const;
    [[nodiscard]] bool is_library_root(std::string_view uri) const;                       // Folder or Root
    [[nodiscard]] std::optional<std::string> history_key(std::string_view uri) const;     // File only
    [[nodiscard]] std::span<const SchemeRule> rules() const noexcept { return rules_; }

private:
    std::vector<SchemeRule> rules_;
};

// [A-Za-z0-9._~-]{1,256}, and neither "." nor "..".
[[nodiscard]] bool is_remote_id(std::string_view s) noexcept;

} // namespace mpvx
```

### 27.2 `include/mpvx/plugin.hpp`

```cpp
// include/mpvx/plugin.hpp: no glaze or curl types
#pragma once
#include "mpvx/library_source.hpp"
#include "mpvx/remote_uri.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct mpv_handle;

namespace mpvx::plugin {

using Json = std::string;  // one raw JSON value, not yet decoded

enum class ErrorCode : int {
    ParseError = -32700, InvalidRequest = -32600, MethodNotFound = -32601, InvalidParams = -32602,
    Internal = -32603,  // stubs return this with message "not implemented"
    PermissionDenied = -32001, NotFound = -32002, Cancelled = -32003, NotNow = -32004, Stale = -32005,
    Unavailable = -32006,
};
struct ErrorAction { std::string label; std::string command; Json args; };
struct Error {
    ErrorCode code{ErrorCode::Internal};
    std::string message;
    std::string user_message;           // data.user_message, at most 300 characters
    std::string permission;             // data.permission, for PermissionDenied
    std::optional<ErrorAction> action;  // data.action
};
template <typename T> using Result = std::expected<T, Error>;

enum class Permission : uint8_t {
    PlayerObserve, PlayerPaths, PlayerControl, PlayerOpenUri, PlayerYtdl, PlayerReadFile, PlayerAddSubtitles,
    LibraryRead, LibraryProvide, Network, Secrets, SignIn, Notifications, BrowserCookies,
};
[[nodiscard]] std::optional<Permission> permission_from(std::string_view name) noexcept;  // "player.observe"
[[nodiscard]] std::string_view permission_name(Permission p) noexcept;

enum class PluginState : uint8_t { Stopped, Blocked, Starting, Ready, Backoff, Failed, Stopping };
enum class BlockReason : uint8_t { None, NoSandbox, MissingRuntime, NotApproved, Incompatible, Revoked, BadPackage };
enum class PluginOrigin : uint8_t { Bundled, Index, Unlisted, Development };

struct PluginView {
    std::string id, name, version;
    PluginOrigin origin{PluginOrigin::Bundled};
    bool enabled{false};
    bool isolated{true};
    PluginState state{PluginState::Stopped};
    BlockReason reason{BlockReason::None};
    std::string message;                // the reason and its fix, for Settings
    std::vector<Permission> permissions;
};

struct HostOptions {
    std::filesystem::path state_dir, cache_dir, data_dir, runtime_dir, bundled_dir;  // each is ".../mpvx"
    std::filesystem::path bwrap{"/usr/bin/bwrap"};
    std::filesystem::path launcher;     // mpvx-plugin-launch
    std::string index_url;              // folder holding index.json and index.json.sig
    std::vector<std::array<std::uint8_t, 32>> index_keys;  // Ed25519 public keys
    // Test seams. The shipped app never sets them.
    bool allow_loopback_http{false};    // §8.2: http://127.0.0.1:<port> passes the URL rules
    double time_scale{1.0};             // multiplies every deadline and backoff delay
};

class PluginHost {
public:
    [[nodiscard]] static std::shared_ptr<PluginHost> create(HostOptions options);
    virtual ~PluginHost() = default;

    // First step of quitting: pending and new requests fail with Unavailable, so no mpv thread
    // stays blocked. Call it before any mpv handle is destroyed.
    virtual void begin_shutdown() = 0;
    virtual void shutdown() = 0;        // §6.4; returns within 3 s

    [[nodiscard]] virtual std::vector<PluginView> plugins() const = 0;
    [[nodiscard]] virtual std::vector<std::string> log(std::string_view id) const = 0;  // at most 500 lines
    virtual void set_on_changed(std::function<void()> fn) = 0;                          // called on T9
    virtual void set_enabled(std::string_view id, bool on) = 0;
    virtual void restart(std::string_view id) = 0;
    virtual void run_command(std::string_view id, std::string_view command, Json args, Json context) = 0;

    virtual Result<void> register_schemes(mpv_handle* handle, bool is_player) = 0;
    [[nodiscard]] virtual std::shared_ptr<LibrarySource> make_source(std::string_view root_uri) = 0;
    [[nodiscard]] virtual std::optional<Error> last_stream_error(std::string_view uri) const = 0;
};

} // namespace mpvx::plugin
```

### 27.3 `sdk/cpp/channel.hpp`, `transport.hpp`

```cpp
// sdk/cpp/channel.hpp, sdk/cpp/transport.hpp
#pragma once
#include "mpvx/plugin.hpp"
#include <variant>

namespace mpvx::plugin {

inline constexpr std::size_t kMaxLineBytes = 4u << 20;  // without the newline
inline constexpr std::int64_t kMaxIntegerId = (std::int64_t{1} << 53) - 1;

using RequestId = std::variant<std::int64_t, std::string>;
struct Request { RequestId id; std::string method; Json params; };  // params: "" if absent
struct Notification { std::string method; Json params; };
struct Reply { RequestId id; std::expected<Json, Error> outcome; }; // `"result": null` gives "null"
using Message = std::variant<Request, Notification, Reply>;

struct LogLine { std::string text; };                               // a line that doesn't start with '{'
struct BadLine { ErrorCode code; std::optional<RequestId> id; };    // answered; counts as a fault
using Decoded = std::variant<Message, LogLine, BadLine>;
[[nodiscard]] Decoded decode_line(std::string_view line);           // pure; fuzz_plugin_envelope
[[nodiscard]] std::string encode(const Message& m);                 // ends in exactly one '\n'

class LineSplitter {
public:
    // Appends every complete line. False once a line is longer than kMaxLineBytes.
    [[nodiscard]] bool feed(std::string_view bytes, std::vector<std::string>& lines);
    [[nodiscard]] bool finish(std::vector<std::string>& lines);     // end of stream
private:
    std::string partial_;
};

class Transport {
public:
    virtual ~Transport() = default;
    [[nodiscard]] virtual bool send(std::string_view line) = 0;     // false: the other side is gone
    virtual void set_on_bytes(std::function<void(std::string_view)> fn) = 0;
    virtual void set_on_closed(std::function<void()> fn) = 0;
    virtual void close_input() = 0;                                 // the plugin sees end of file
};
[[nodiscard]] std::pair<std::unique_ptr<Transport>, std::unique_ptr<Transport>> make_in_process_pair();

} // namespace mpvx::plugin
```

### 27.4 `src/plugin/`: Parts Tested on Their Own

```cpp
// src/plugin/{manifest,supervisor,sandbox,remote_stream,remote_index,index_client,installer}.hpp
#pragma once
#include "sdk/channel.hpp"

namespace mpvx::plugin {

// --- Manifest (§4.2) ---
struct Manifest {
    int manifest{0};
    std::string id, name, version, description, author, license, homepage;
    int protocol{0};
    enum class Runtime : uint8_t { Native, Python3 } runtime{Runtime::Native};
    std::string entry, min_version;
    std::vector<std::string> activation;
    std::vector<Permission> permissions;
    std::vector<SchemeRule> schemes;
    std::vector<std::string> stream_hosts, auth_hosts, links;
    Json settings, commands;
};
struct ManifestError { std::string field; std::string message; };
[[nodiscard]] std::expected<Manifest, ManifestError> parse_manifest(std::string_view json);  // fuzz_plugin_manifest
[[nodiscard]] std::optional<int> compare_versions(std::string_view a, std::string_view b);   // <0, 0, >0; nullopt: not SemVer

// --- Supervisor (§6.1): pure, driven by a fake clock in tests ---
enum class Event : uint8_t {
    Activate, InitReply, Fault, BackoffOver, Exited, Disable, Enable, Restart, NewVersion, Quit, Block, Unblock,
};
struct Step {
    PluginState state{PluginState::Stopped};
    bool spawn{false};
    bool begin_stop{false};
    std::optional<std::chrono::milliseconds> backoff;
    friend bool operator==(const Step&, const Step&) = default;
};
class Supervisor {
public:
    using Time = std::chrono::steady_clock::time_point;
    explicit Supervisor(bool enabled, bool failed_before = false);
    Step on(Event e, Time now);
    [[nodiscard]] PluginState state() const noexcept { return state_; }
    [[nodiscard]] bool enabled() const noexcept { return enabled_; }
private:
    PluginState state_{PluginState::Stopped};
    bool enabled_{false};
};

// --- Sandbox (§7) ---
struct SandboxSpec {
    std::string id, instance;
    std::filesystem::path plugin_dir, state_dir, cache_data_dir, run_dir;
    std::vector<std::string> command;                       // after "--"
    std::vector<std::filesystem::path> read_write, read_only;  // §7.3 grants
    bool network{false};
};
struct SystemLayout {                                       // what the real system looks like
    std::vector<std::pair<std::string, std::string>> root_links;  // {"/lib64","usr/lib64"}; "" = real folder
    std::vector<std::filesystem::path> etc;                 // the §7.1 files under /etc that exist
    std::filesystem::path resolv_conf_target;               // "" = not a symlink
};
[[nodiscard]] std::vector<std::string> sandbox_argv(const SandboxSpec& spec, const SystemLayout& sys);
enum class GrantError : uint8_t { NotAbsolute, Missing, WrongType, Reserved, MpvxData, WholeHome, Nested };
[[nodiscard]] std::expected<void, GrantError> check_grant(const std::filesystem::path& chosen, bool executable,
                                                          const std::vector<std::filesystem::path>& others,
                                                          const std::filesystem::path& home,
                                                          const std::vector<std::filesystem::path>& mpvx_dirs);

// --- Remote streams (§8) ---
struct HttpSource {
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::optional<double> expires_in_s;
};
[[nodiscard]] bool host_matches(std::string_view host, const std::vector<std::string>& patterns);
[[nodiscard]] Result<void> check_http_source(const HttpSource& s, const std::vector<std::string>& stream_hosts,
                                             bool allow_loopback_http = false);

// --- Library mirror (§9) ---
enum class NodeKind : uint8_t { Folder, Video, Subtitle, Image };
struct Node {
    std::string id, name;
    std::vector<std::string> parents;
    NodeKind kind{NodeKind::Video};
    std::string target, tag;
    std::optional<std::uint64_t> size;
    std::optional<std::int64_t> mtime_ms;
    std::optional<double> duration;
    std::optional<std::uint32_t> width, height;
    bool thumb{false};
};
struct Page {
    std::string space;
    bool reset{false};
    std::vector<Node> upsert;
    std::vector<std::string> remove;
    std::optional<std::string> cursor;
    bool done{false};
};
class RemoteIndex {
public:
    explicit RemoteIndex(std::filesystem::path mirror_dir, std::size_t max_nodes = 500'000);
    [[nodiscard]] bool load();                                   // false: ask for a full listing
    [[nodiscard]] std::optional<std::string> cursor(std::string_view space) const;
    void begin_sync(std::string_view space);
    void abandon_sync(std::string_view space);                   // plugin died or went quiet
    [[nodiscard]] Result<void> apply(const Page& page);          // all of the page or nothing
    [[nodiscard]] std::optional<Node> node(std::string_view space, std::string_view id) const;
    void children(std::string_view space, std::string_view folder, const std::function<bool(const Node&)>& visit) const;
    [[nodiscard]] std::size_t size() const;
private:
    std::filesystem::path dir_;
    std::size_t max_nodes_;
};

// --- Browser sign-ins (§10.9) ---
[[nodiscard]] std::optional<std::string> cookie_site(std::string_view url);  // "https://youtu.be/x" → "youtube.com"
[[nodiscard]] std::string filter_cookies(std::string_view netscape, std::string_view site);  // fuzz_cookie_filter

// --- Index and installer (§11) ---
enum class InstallError : uint8_t {
    BadSignature, BadIndex, OldSerial, WrongSize, WrongHash, NoDigest, NoMatchingAsset, TooLarge, TooManyFiles, TimedOut,
    BadArchive, ForbiddenEntry, BadManifest, Mismatch, RepositoryChanged, RateLimited, Offline, DiskFull,
};
struct Asset { std::string name, url, sha256; std::uint64_t size{0}; };
[[nodiscard]] bool verify_index(std::string_view index, std::string_view signature,
                                const std::vector<std::array<std::uint8_t, 32>>& keys);
struct IndexInfo { std::uint64_t serial{0}; std::chrono::sys_seconds expires; std::size_t plugins{0}; };
[[nodiscard]] std::expected<IndexInfo, InstallError> read_index(std::string_view index, std::uint64_t last_serial);
[[nodiscard]] std::expected<Asset, InstallError> pick_unlisted_asset(const std::vector<Asset>& assets, std::string_view platform);
[[nodiscard]] std::optional<std::string> parse_digest(std::string_view digest);  // "sha256:<64 hex>" → lowercase hex
[[nodiscard]] std::expected<Manifest, InstallError> check_unpacked(const std::filesystem::path& staging);

} // namespace mpvx::plugin
```

### 27.5 `src/plugin/wire/`: Every Message

```cpp
// src/plugin/wire/*.hpp: member names are the JSON names. optional = may be absent.
#pragma once
#include "mpvx/plugin.hpp"
#include <map>

namespace mpvx::plugin::wire {
template <class T> using Opt = std::optional<T>;
using Str = std::string;
template <class T> using List = std::vector<T>;
struct Empty {};

// Lifecycle
struct HostInfo { Str name, version, platform; };
struct Paths { Str state, cache, run; };
struct InitializeParams { int protocol; HostInfo host; Str instance; Paths paths; List<Str> permissions; Json settings; };
struct InitializeResult { int protocol; Opt<List<Str>> subscribe; };
struct CancelParams { Json id; };
struct SettingsChangedParams { Json values; };                       // every setting, not only the changed one
struct CommandContext { Str source; Opt<Str> item, uri, folder, job; };  // source: player|item|link|global|settings|page|job|error
struct CommandRunParams { Str command; Json args; CommandContext context; };
struct CommandRunResult { Opt<Str> open_url; };
struct SetAutostartParams { bool enabled; };

// Player events. `load` is null when nothing is open; the other members are then absent.
struct PlayerFile { Opt<std::uint64_t> load; Opt<Str> title; Opt<double> duration; Opt<bool> remote; Opt<Str> uri; };
struct PlayerClock { std::uint64_t load; double position, speed; bool paused, buffering; std::int64_t at_ms; };
struct PlayerChapter { std::uint64_t load; int index; Str title; double start; Opt<double> end; };
struct Track { int id; Str kind, title, language, codec; bool selected, external; };  // kind: video|audio|subtitle
struct PlayerTracks { std::uint64_t load; List<Track> tracks; };
struct PlayerVolume { double volume; bool muted; };
struct Chapter { Str title; double start; Opt<double> end; };
struct ChaptersResult { std::uint64_t load; List<Chapter> chapters; };
struct PlayerEnded { std::uint64_t load; Str reason; };              // eof|stopped|replaced|error
struct PlayerStatus { PlayerFile file; Opt<PlayerClock> clock; Opt<PlayerChapter> chapter; Opt<PlayerTracks> tracks; PlayerVolume volume; Str loop; };

// Player control
struct SeekParams { Opt<double> to, by; Opt<std::uint64_t> load; Opt<bool> exact; };  // exactly one of to, by
struct SetVolumeParams { double volume; };
struct SetMuteParams { bool muted; };
struct SetSpeedParams { double speed; };
struct SetLoopParams { Str mode; };                      // off, video or queue
struct SetFullscreenParams { bool fullscreen; };
struct SetTrackParams { Str kind; Opt<int> id; Opt<std::uint64_t> load; };             // id null = off
struct OpenParams { Opt<Str> item, uri; };                                             // exactly one
struct YtdlResult { std::uint64_t load; Str webpage_url, format; Json info; };
struct ReadParams { std::uint64_t load, offset, length; };
struct ReadResult { Str data; std::uint64_t size; };                 // data: base64
struct AddSubtitlesParams { std::uint64_t load; Str title; Opt<Str> language; Str format, text; Opt<bool> select; };

// Library and queue
struct Item { Str item, title; Str kind; Opt<double> duration, position; Opt<bool> watched; Opt<Str> folder; Opt<int> index; Opt<bool> available; };  // kind: video|folder; the last two only in playlists.get
struct SearchParams { Str query; Opt<Str> cursor; Opt<int> limit; };
struct ContinueWatchingParams { Opt<Str> cursor; Opt<int> limit; };
struct ListParams { Opt<Str> folder, cursor; Opt<int> limit; };
struct ItemsResult { List<Item> items; Opt<Str> cursor; };           // no cursor = last page
struct QueueResult { List<Item> items; Opt<int> current; };
struct QueueAddParams { Str item; Opt<bool> next; };
struct QueueRemoveParams { int index; Str item; };                   // both must match; also of queue.play
struct PlaylistInfo { Str playlist, name; std::uint64_t count; Opt<bool> read_only; };
struct PlaylistsResult { List<PlaylistInfo> playlists; };            // the last changed first
struct PlaylistGetParams { Str playlist; Opt<Str> cursor; Opt<int> limit; };
struct PlaylistPlayParams { Str playlist; Opt<int> index; Opt<Str> item; };  // both or neither; both must match
struct PlaylistCreateParams { Str name; Opt<List<Str>> items; };
struct PlaylistCreateResult { Str playlist; std::uint64_t added; };
struct PlaylistAddParams { Str playlist; List<Str> items; };
struct PlaylistAddResult { std::uint64_t added; };
struct PlaylistRemoveParams { Str playlist; int index; Str item; };  // an entry; both must match
struct PlaylistMoveParams { Str playlist; int index; Str item; int to; };
struct PlaylistRenameParams { Str playlist, name; };
struct SetWatchedParams { List<Str> items; bool watched; };          // of library.set_watched
struct PlaylistIdParams { Str playlist; };                           // of playlists.delete and playlists.restore

// Providing a source
struct HttpSource { Str url; std::map<Str, Str> headers; Opt<double> expires_in_s; };
struct OpenSourceParams { Str uri; };
struct OpenSourceResult { Str name; std::uint64_t size; Opt<HttpSource> http; };
struct RenewParams { Str uri; int status; Str body; int attempt; Opt<std::int64_t> retry_after_s; };
struct RenewResult { Opt<HttpSource> http; Opt<std::int64_t> retry_after_ms; };         // exactly one
struct Root { Str uri, space, folder, name; Opt<Str> detail; Str state; Opt<Str> message; Opt<bool> add; Opt<Json> action; };
struct RootsParams { List<Root> roots; Opt<List<Str>> forget; };
struct RefusedRoot { Str uri, reason; };                             // reason: limit|already_added|foreign_scheme|invalid
struct RootsResult { List<Str> added; List<RefusedRoot> refused; };
struct SyncParams { Str space; Opt<Str> cursor; };
struct NodeWire {
    Str id, name, kind; List<Str> parents; Opt<Str> target, tag; Opt<std::uint64_t> size; Opt<std::int64_t> mtime_ms;
    Opt<double> duration; Opt<std::uint32_t> width, height; Opt<bool> thumb;
};
struct PageParams { Str space; Opt<bool> reset; List<NodeWire> upsert; List<Str> remove; Opt<Str> cursor; bool done; };
struct ThumbnailParams { Str uri; int max_dim; };
struct ThumbnailResult { Opt<HttpSource> http; };                    // absent = no preview
struct SidecarsParams { Str uri; };
struct Sidecar { Str uri, name, kind; };                             // kind: subtitle|image
struct SidecarsResult { List<Sidecar> files; };
struct ResolveLinkParams { Str url; };
struct ResolveLinkResult { Str uri, kind; Opt<Str> name; };          // kind: file|folder
struct BrowseParams { Opt<Str> space, folder, cursor; Str purpose; };  // no space = list the spaces; purpose: library|save
struct BrowseEntry { Str space, folder, name; bool selectable; Opt<Str> detail; };
struct BrowseResult { List<BrowseEntry> entries; Opt<Str> cursor; bool can_create; };
struct CreateFolderParams { Str space, folder, name; };

// Host services
struct SecretKeyParams { Str key; };
struct SecretSetParams { Str key, value; };
struct SecretGetResult { Str value; };
struct SecretListResult { List<Str> keys; };
struct AuthBeginResult { Str session, redirect_uri; };
struct AuthOpenParams { Str session, url; };
struct AuthOpenResult { std::map<Str, Str> params; };
struct CookiesGetParams { Str url; };
struct CookiesGetResult { Str site, cookies; };                       // cookies: Netscape format
struct ToastParams { Str text; };
struct NotifyParams { Str title, body; };
struct ConfirmParams { Str title, text, confirm; Opt<bool> danger; };
struct ConfirmResult { bool confirmed; };
struct FormParams { Str title; Opt<Str> text; Json fields; Str submit; };
struct FormResult { Json values; };
struct PickFileParams { Str title; Opt<List<Str>> extensions; };
struct PickFileResult { Str name, data; };                           // data: base64
struct PickFolderParams { Str title, purpose; Opt<Str> space; };
struct PickFolderResult { Str space, folder, name; };
struct PageAction { Str label, command; Opt<Json> args; Opt<bool> danger; };
struct PageRow { Opt<Str> icon; Str title; Opt<Str> detail, state; Opt<double> progress; Opt<List<PageAction>> actions; };
struct PageSection { Str title; Opt<Str> kind; List<PageRow> rows; };  // kind: list (default) | steps
struct PageUiParams { List<PageSection> sections; };
struct JobPhase { Str label; double done, total; };                  // total 0 = unknown
struct JobParams { Str id, title; Opt<Str> detail; Str state; Opt<List<JobPhase>> phases; Opt<Str> unit; Opt<double> eta_s; Opt<Str> message; Opt<List<PageAction>> actions; };
struct JobRemoveParams { Str id; };
} // namespace mpvx::plugin::wire
```

---

## 28. Test Plan Hints

### 28.1 Fuzz and Property Targets

| Target | Function | Property |
| :--- | :--- | :--- |
| `fuzz_plugin_envelope` | `LineSplitter`, `decode_line` | No crash. Splitting the bytes differently gives the same lines. `decode_line(encode(m))` gives `m`. |
| `fuzz_plugin_manifest` | `parse_manifest` | No crash. An accepted manifest follows every rule in §4.2. |
| `fuzz_scheme_template` | `SchemeTable::add`, `parse` | An accepted address never contains `..` as an ID. A `history_key` starts with its scheme. |
| `fuzz_plugin_index` | `verify_index`, `read_index` | Changing any byte makes the signature fail. |
| `fuzz_plugin_page` | `RemoteIndex::apply` | Pages applied twice give the same tree. Walking always ends. A refused page changes nothing. |
| `fuzz_http_source` (new) | `check_http_source`, `host_matches` | An accepted header has no control character except tab. An accepted host is covered by the list. |
| **[H-50]** `fuzz_cookie_filter` (new) | `cookie_site`, `filter_cookies` | Every line in the result is in the input and belongs to the site. `notyoutube.com` and `youtube.com.evil.org` never pass for `youtube.com`. |
| `fuzz_supervisor` (new) | `Supervisor::on` | Any sequence of events ends in a state of §6.1. A plugin that is turned off never starts. At most five starts without a user action in 5 minutes of failures. |
| **[H-46]** Property test, no fuzzer | `sandbox_argv` | For any accepted grants, no mount point is inside a folder that is mounted writable. |

### 28.2 Real or Fake

| Dependency | Use | Why |
| :--- | :--- | :--- |
| `bwrap`, Landlock | **Real**, skipped with a message where missing | The behaviour that matters is the kernel's. The command line itself is tested through `sandbox_argv` without running it. |
| Plugin process | **Real** (`fake-plugin`) for pipes, exits and signals; `make_in_process_pair` for the protocol | |
| Clock | **Fake** | Backoff and deadlines. Use `time_scale` for tests with real processes. |
| HTTP server | **Fake**, on `127.0.0.1` through `allow_loopback_http`; two ports count as two hosts | Redirects and lost headers must be seen on the wire |
| GitHub | **Fake**, answers recorded from the real API | 60 requests per hour |
| Google | `fake_google` | As today |
| Keyring | The file store (`force_file_secrets` today) | |
| MCP client | A small client with the Go SDK, and one that uses the old handshake | |
| libmpv | **Real** | As in `tests/test_player.cpp` |

### 28.3 Results That a Stub Already Gives

Each of these passes without any code, so it needs a second case that must give the opposite:

- `host_matches` → `false`: also test a host that matches.
- `SchemeTable::parse` → empty: also a valid address of each of the five forms.
- `verify_index` → `false`: also a correct signature, with each of the two keys.
- `Supervisor` → `Stopped`: test "turned off plugins don't start" only next to "turned on plugins do".
- "Nothing was applied" for a refused page: apply a good page first, and check that it is still there.
- "No headers were sent to the other host": check that the first host got them.
- "The plugin can't read the file": check that the same file can be read outside the sandbox, and that the plugin can read `/plugin`.
- "No network" in the sandbox: also run it with the permission.
- `player.read` past the end → `""`: also a read that returns bytes.
- Fifth request → `not_now`: check that the first four were answered.

### 28.4 Requirements That Were Hard to Test

- §19.5 "No change" and "None measurable" need numbers. Proposed: the median of 20 runs, with less than 5 % difference or less than 2 ms.
- §1.1 "never blocks the GUI": every `PluginHost` method called from T0 returns within 1 ms while a fake plugin hangs.

---

## 29. Open Questions from Hardening

The numbers continue from §21. Each names the behaviour written above, so tests can be written now and changed if the answer is different.

| # | Question | As written | Who | Blocks |
| :--- | :--- | :--- | :--- | :--- |
| ~~5~~ | ~~What should happen on systems whose `bwrap` has CVE-2026-87766?~~ **[H-46] Closed by the owner, 2026-12-22:** older versions are allowed, with a note in Settings. The advisory shows that §7.1 doesn't meet the condition for the bug. This wasn't tried on an old version. | §7.1 | – | – |
| ~~6~~ | ~~Should mpvx filter what a plugin sends to Discord?~~ **[H-47] Closed by the owner, 2026-12-22:** Discord support is removed. | §10.8 | – | – |
| ~~7~~ | ~~Is H-27 the right way for plugins to add and remove library folders?~~ **[H-51] Closed by the owner, 2026-12-22:** yes. | §9.1 | – | – |
| ~~8~~ | ~~Browser cookies~~ **[H-50] Closed by the owner, 2026-12-22:** any browser. | §10.9 | – | – |
| 9 | **Does a repository's numeric ID stay the same after renaming?** GitHub doesn't document it. If not, a renamed repository only looks like a different one and updates are refused, which is safe. | Updates are refused | P0 check with a test repository | Nothing |
| 10 | **Do Google's two undocumented `403` reasons still exist?** | Kept from today's code | P0 check with a real account | The last check of Phase 4 |

### 29.1 Ready for Tests?

| Condition | Result |
| :--- | :--- |
| No test depends on an unverified claim about a third party | **Fails** for Ubuntu (P0-V2). Passes for the rest **[H-50]**; cookies are tested with made-up profiles. |
| No dependency ends during the project without a plan | Passes. Google's billing change is noted in §25. |
| Every edge case has a concrete result | Passes |
| Every state and event is defined | Passes (§6.1) |
| The stubs compile | Passes (§27) |

**Tests for Phases 0 and 2 can be written now.** So can those for Phase 1 **[H-46]**, now that question 5 is closed; whether they pass on a default Ubuntu is P0-V2. Those for Phase 3 can be written too **[H-47]**. **[H-51]** Nothing in Phase 4 waits for a decision any more. What remains are checks on real systems and accounts: P0-V2, P0-V4, P0-V7 and questions 9 and 10.

---

## 30. Implementation Notes

Where the code differs from the text above, this section is right.

### 30.1 Results of the Phase 0 Checks

| ID | Result |
| :--- | :--- |
| P0-V1 | Confirmed: glaze 9.1.0 with reflection compiles to arm64 objects with clang-p2996. Types used for JSON must be in a named namespace, not local to a function: clang can't reflect types without linkage. |
| P0-V2 | Confirmed on Fedora 45, on the host (Silverblue) and in a Toolbx container. **Open:** Ubuntu 24.04 and 26.04. |
| P0-V5 | Open. |
| P0-V7 | Confirmed: yt-dlp saves and merges a YouTube video inside the sandbox. |

### 30.2 Decisions and Corrections

| Tag | Section | What | Why |
| :--- | :--- | :--- | :--- |
| I-1 | §3.4 | The saved scheme rules are installed before `config.toml` is read. A well-formed address whose scheme nobody describes is kept and shown as missing, and so are such keys in the watch history. | `normalize_library_roots` drops folders it doesn't know, and the next save would have made that permanent. A damaged `plugins.json` would have cost the user their folders, against §12.3. |
| I-2 | §3.4 | A rule whose file, folder and root templates can match the same address is refused. `mpvx` and `ytdl` are reserved as well. | The kind of an address must not depend on the order of the checks. |
| I-3 | §27.2 | `PluginHost::create(options, app)` also takes an `AppBridge`: the functions through which the host reaches the player, the queue and the window. New: `app_ready()`, `media_changed()`, `notes()`, and `PluginView::commands`, `HostOptions::{enabled, dev, trace}`. `register_schemes`, `make_source`, `last_stream_error`, `run_command` and the index options come with the phases that need them. | The stubs had no way to do anything in the app. |
| I-4 | §5.6 | `Player` has a second observer besides its callbacks, `set_media_observer`, and `media_state()`, one consistent picture of what is playing. | `set_callbacks` holds one set, which the app uses. |
| I-5 | §5.6 | `queue.clear` keeps the current entry. `queue.add` to an empty queue plays the item. | Both are what the user's own controls do. |
| I-6 | §5.4 | `player.ended` is sent once per file, also when a file is replaced or stopped. | mpv reports the end of the old file after the new one was asked for. |
| I-7 | §10.3 | `[plugin-<id>]` tables stay with the unknown tables of `config.toml`, and mpvx reads and changes single keys in them. Only `enabled` is known without the plugin. | Keeps tables of plugins that aren't installed byte for byte, without a second mechanism. |
| I-8 | §7.1 | `/etc/resolv.conf` is resolved, and its folder is bound only if it is one of the known ones. | It can be a link to any place. |
| I-9 | §7.3 | `check_grant` returns the resolved path, and that is what gets bound. | The path could be changed between the check and its use. |
| I-10 | §16 | `mpvx-plugin-launch` is linked without the C++ library, and is never built with sanitizers. | It has an AppArmor profile that allows user namespaces, so it should contain as little as possible. |
| I-11 | §16 | The options can be given in any order. `--plugin-no-sandbox` doesn't work with `--plugin-check`. | §16 lists it only for `--plugin-dev`. |
| I-12 | §16 | The SDK's headers are in `sdk/cpp/include/sdk/`. `transport.hpp` moves to Phase 4. | It gets its first user there, the in-process plugin of §13.5. |
| I-13 | §12.1 | In Phase 1 the page shows switch, state, reason, commands, log and **Restart**. Permissions, homepage and **Remove** come with installing. | §20 |
| I-14 | §11.4 | Where isolation doesn't work, nothing can be installed. mpvx checks that before it downloads anything, and says why. | `tar` would have to unpack an unknown archive without a sandbox. |
| I-15 | §27.2 | Downloads and unpacking have their own worker thread, besides the one for checks. | A slow download would have delayed the start of every plugin. |
| I-16 | §11.3, §11.5 | The last good list is `$XDG_STATE_HOME/mpvx/plugins-index.json`, with its `.sig`. Until mpvx has public keys, there is no list, and the page says so. | |
| I-17 | §11.4 | An ID belongs to the repository it was first installed from. Another one with that ID is refused until the first is removed, and its data too. An unlisted plugin can't take the ID of a bundled one. | The data, the settings and the approvals of one plugin would have gone to another. |
| I-18 | §7.2, §11.4 | The user's approval includes `stream_hosts`, `auth_hosts` and `links`, not only the permissions. A new host asks again. | [H-21] asks for this. |
| I-19 | §11.4 | After an update the new version is on trial until it is `Ready` once. Its first failure brings back the previous version, with a notice. The newer one stays on offer, so the user can try again. | "Fails before reaching `Ready`" didn't say how many attempts it gets. |
| I-20 | §10.4 | The user's own shortcuts come before the defaults of plugins. A command for `item` only acts on the playing video. One for `link` only isn't on the Keybinds page, because a key has no link. | §10.4 doesn't say which plugin gets a shortcut that two want. |
| I-21 | §10.4 | An opened address goes to the first plugin that is turned on, has it in `links` and has a `link` command. mpvx then doesn't open it itself. | |
| I-22 | §10.3 | The tables of `[plugin-<id>]` and the shortcuts are read again from the kept lines of `config.toml` (I-7). A value that isn't allowed is shown with the reason, and the default is used. | |
| I-23 | §12.3 | The banners for folders of a missing plugin come in Phase 4. Until then such folders are listed as missing in Settings › Library. | Only then can a plugin have folders. |
| I-24 | §12.2 | `player.read_file` is emphasized as well. A plugin that isn't on the list has a sentence that nobody reviewed it, and its button is red. | §7.2 calls the permission a risk; the dialog looked the same for both kinds. |
| I-25 | §10.7 | `player.add_subtitles` refuses text that doesn't start like its `format`: `[Script Info]` for `ass`, `WEBVTT` for `vtt`, a number and a line with `-->`, or that line alone, for `srt`. The error is `-32602`. | mpv recognizes a file by its content, not its name. Text that starts like a playlist or an EDL file could have made mpv open any file or address for a plugin without network access. |
| I-26 | §5.6 | `folder` of an item is the ID of the folder it is in, for `library.list`. It is missing if that folder isn't in the library. Folders have IDs of their own: they can be listed, but not opened or queued. | The stub had a string without saying what it holds, and a path isn't allowed there. |
| I-27 | §5.6 | `cursor` is a position in the list. If the library changes between two pages, an entry can be missing or appear twice. `library.changed` tells the plugin to start again. | Keeping a list for each plugin would need a limit and a time to forget it. |
| I-28 | §5.6 | `library.continue_watching` leaves out web addresses. | An address can contain a password or a private link, and `title` would show it if the page has no title. |
| I-29 | §5.6 | `library.changed` is sent at most every 2 s. The last change is never lost. | A folder that is being copied changes many times a second. |
| I-30 | §10.4 | `ui.toast` comes in Phase 3, before the rest of `ui.*`. The text has the plugin's name in front. | The MCP plugin needs it (§14.3), and the user should see who is talking. |
| I-31 | §10.6 | `player.read` uses the same rules as the pictures on the seek bar: a video on Drive isn't read on a metered connection, or if the user turned those pictures off for Drive. The error is `not_now` for both. | It is the same traffic, and the user has already decided about it. |
| I-32 | §14.1 | The bridge connects when the first tool is used, not when it starts, and looks for a window again after its window was closed. The toast therefore appears at the first use. | MCP clients start all their servers at once, whether they use them or not. |
| I-33 | §14.2 | One more tool, `list_folder`. | Without it, the folders that `search_library` finds would be of no use. |
| I-34 | §14.3 | The plugin passes on only the 15 methods that its tools need, whoever connects to its socket. | |
| I-35 | §8, §9 | The parts of `mpvx_plugin` for videos: `remote_stream`, `remote_index`, `remote_provider`, `remote_hub` and `remote_sync`. Folders are synced when they are first needed, when the library view is entered, and on **Refresh**. | `remote_source.cpp` of §3.2 would have had four tasks. The view is a better moment than the focus of the window. |
| I-36 | §5.4, §9.1 | `initialize` has `folders`: the user's library folders of this plugin. `library.folders {folders}` is sent when they change. | A folder can be added with a link, in Settings, or by hand in `config.toml`. The plugin has to describe it, or mpvx can't show it. |
| I-37 | §9.2 | A sync is repeated after its last page if the user has added a folder of this space meanwhile, and started at once if it was over. If no folder of a space is `ready` or `connecting` any more, its sync is given up. | What a plugin lists depends on the folders. Without the second rule, an account that goes offline would hold a sync open for 120 s. |
| I-38 | §10.4 | Dialogs, `auth.begin`, `auth.open` and `forget` need a command that is still unanswered. A form has only switches, choices, numbers, texts and checklists. | A plugin could otherwise ask at any time. A folder or program chosen in a form would be a grant (§7.3), which belongs in Settings. |
| I-39 | §10.2 | mpvx shows a dialog with **Cancel** while the browser is open. The page that ends the sign-in names the plugin. | The user may close the browser without signing in. |
| I-40 | §10.1 | Without a keyring, passwords are in `$XDG_STATE_HOME/mpvx/plugin-secrets.json`, readable only by the user. The page of the plugin says so. | Not in the file of the built-in Drive: an older mpvx would delete entries that it doesn't know. |
| I-41 | §10.4, §10.5 | The page and the jobs of a plugin are forgotten when it stops. Unfinished jobs show "Continues when … starts again". Until Phase 5, the built-in Drive has its own list of transfers. | The buttons on them would do nothing. |
| I-42 | §10.4 | Icons of a row: `account`, `cloud`, `folder`, `video`, `link`, `info`, `warning`, `check`, `clock`, `settings`. An unknown name shows none. | §10.4 left the names open. |
| I-43 | §10.4 | A plugin with a page or settings appears in the list at the side of Settings, at most 6 of them. The others are on the Plugins page. | |
| I-44 | §12.3 | The banner over the library shows the first folder that needs something, with **Not now**. | |
| I-45 | §10.9 | ~~Plugins started with `--plugin-dev` can't use the browser's sign-ins either.~~ (I-83) Removing a site removes it for every browser. | |
| I-46 | §9.4 | `frame_thumbnails` in a plugin's settings also switches the pictures that mpvx takes from its videos. | It is the same traffic, and the setting had this meaning in `[cloud]`. |
| I-47 | §9.3 | `source.create_folder` answers with an entry as in `source.browse`. | The dialog shows the new folder at once and can choose it. |
| I-48 | §3.2, §16 | The structs of the messages are in `sdk/cpp/include/sdk/wire/`. New in the SDK: `client.hpp` (a plugin's side of the connection), `transport.hpp`, `files.hpp`. | The Drive plugin uses the same structs as mpvx. |
| I-49 | §13.5 | `HostOptions::linked`: a plugin inside mpvx gets one end of a socket pair instead of two queues. Its thread can't be killed, only cut off, so it must end soon after the connection does. | mpvx's side is the same code as for a process. |
| I-50 | §13.1 | `plugins/gdrive/src/cloud/` has Google's API, accounts, yt-dlp and transfers. The built-in Drive uses the same files until Phase 5. `src/gdrive/` is the plugin. `MPVX_GDRIVE_PLUGIN=ON` puts the plugin in place of the built-in Drive; both are always built and tested. | One copy of the code. Since I-84 it is in `mpvx-plugin-gdrive`. |
| I-51 | §13.2 | Folders with special IDs: `root` (My Drive), `shared-with-me`, and `mpvx-folder` in dialogs, the folder for saved videos before it exists. A list has one position per shared drive, so the cursor is a small JSON object. | Google has no ID for "Shared with me". |
| I-52 | §13.2 | Pictures of accounts aren't shown any more. | A page has no pictures, and a server would have been needed in `stream_hosts` only for them. |
| I-53 | §13.2 | New settings of the plugin: `subtitle_languages`, which came from mpvx's own subtitle setting, and `js_runtime`. | A plugin can't see mpvx's settings. |
| I-54 | §13.2 | `console.cloud.google.com` is in `auth_hosts`, for the buttons of the setup steps. | `open_url` needs a listed host. |
| I-55 | §13.2 | **Reconnect** tries without the browser first if the keyring was locked. | It may be open by now, and then the user has nothing to do. |
| I-56 | §9.2 | No sync starts before the saved list has been read. | It would have listed everything, which costs quota, and reading the file would have ended it. |
| I-57 | §9.2 | The library's search looks at the first 20 000 entries (`kSearchTraversalBudget`), also in plugin folders. | The limit is older than plugins and the same for the built-in Drive. In a larger Drive, a search can miss videos that the folder shows. |
| I-58 | §6.3 | Requests that wait side by side and all miss their deadline count as one miss. Any reply ends the row, also one that comes too late. | One slow server holds up several requests at once. A network that stalled for 5 s ended the Drive plugin and its uploads. |
| I-59 | §9.2 | A page with `done: true` and neither `reset` nor `cursor` never ends a sync. It is applied to the list that is shown and to one that is being made. | A finished upload can be sent just before the plugin gets to a sync. It ended that sync and lost the position. |
| I-60 | §9.2 | After a page of a sync was refused, its end is refused too, until the plugin starts over with `reset`. The folder shows "The list of videos can't be updated." | The entries of that page would have been missing for good, and nobody would have known. |
| I-61 | §9.2 | The limit of nodes counts the list that a page makes, not the one that it replaces. | A library with more than 250 000 nodes couldn't be listed anew. |
| I-62 | §11.4 | The repository's number is also compared when its name is typed in, and after a removal that kept the data. | A new owner of the name could update the plugin without a question that way. |
| I-63 | §11.4, §10.1 | Before a plugin is installed whose ID another one had, the passwords of the other one are deleted, and its table in `config.toml` is emptied. "Remove with its data" empties the table as well. If the passwords can't be deleted, the plugin isn't installed. | I-17 protected the folder with the data, but the user can delete that by hand, as mpvx says. |
| I-64 | §11.4 | A package with a folder that its owner can't read or enter is refused. | What is in such a folder escaped the limits. |
| I-65 | §18 | mpvx holds a lock on the folder of an installed version while it runs. An update in another window leaves that version until the next one. **Remove** deletes all versions. | §18 says so, but nothing did it. A version that **Remove** left would be back at the next start. |
| I-66 | §6.1, §7.4 | **Restart** and **Try again** repeat a check that has failed. One that has succeeded is still done once per launch. | The user has just installed or allowed what was missing. |
| I-67 | §12.2 | Questions about several plugins are asked one after the other. | The second dialog took the place of the first, under the pointer. |
| I-68 | §11.4 | With **Check for updates** turned off, opening the page doesn't load the list either. A button does. | "A setting turns this off." |
| I-69 | §5.6 | Without `player.paths`, `title` is empty if it is the end of the web address. The title of a track from another file has no `?` and what follows. | mpv makes one from the address if there is none, with its keys and passwords. The same reason as for I-28. |
| I-70 | §4.2 | `name` and `author` need characters that can be seen, and can't have ones that change how others look. `name` can't start with "mpvx", and `author` can't contain " · ". | Dialogs name the plugin, so that they can't be taken for mpvx's own (§17). |
| I-71 | §10.4 | A command that ends with `cancelled` and no `user_message` shows nothing. | The user has closed the dialog, and knows it. |
| I-72 | §8.3 | To mpv, a video whose download breaks off has ended. mpvx says why, keeps the position, and doesn't start the next one. | It counted as watched, and the reason was never shown. |
| I-73 | §13.2 | A second `401` for a video is about the account only if the key in between was new. | If the first attempt failed because of the network, a good account was signed out. |
| I-74 | §7.3, §11.4 | An update asks first if the new version makes a folder or a program of a setting that was something else, and `config.toml` has a path for it. So does the first installation. | The path was never chosen for that, but the sandbox would have shown it. |
| I-75 | §10.4 | A command allows dialogs for 10 minutes after it was given or after the last answer. When the user closes two dialogs in a row, it is over, and the plugin gets `cancel`. `open_url` in a later answer is ignored. | A command that is never answered allowed them for ever, and a dialog covers the switch that turns the plugin off. |
| I-76 | §11.4 | Names of repositories are compared without regard to capitals. | They are the same to GitHub. Typed differently, a listed plugin counted as unlisted, and the list couldn't withdraw it. |
| I-77 | §10.1 | A keyring that is locked is unlocked to list a plugin's passwords, if it doesn't say otherwise whose they are. | GNOME's keyring hides that while it is locked. "Remove with its data" then left the passwords behind without a word. |
| I-78 | §8.3 | A question about new headers belongs to the stream, not to the position it is at. A seek neither ends nor repeats it, and with headers that still work it doesn't wait for the answer. | E-51 asked for this, but each seek cancelled the question and the next window asked again. |
| I-79 | §18 | Before Drive saves `cloud-accounts.json`, it takes over what another window has changed, under a lock on the folder. It also looks once a minute (the built-in Drive: when its window gets focus). | Each window wrote its own copy. An account added in one window was lost when the other one saved. |
| I-80 | §10.4, §17 | Dialogs, the consent dialog and the lists in Settings also show the plugin's ID, which is never shortened in a dialog. | Any plugin can choose the name of another one. |
| I-81 | §8.3 | `Retry-After` is followed up to 30 s, like `retry_after_ms`. After that mpvx tries again, although the server asked for more. | Somebody is watching. The limit of 6 renewals ends it if the server still refuses. |
| I-82 | §11.4, §12.1 | Plugins are found and installed in a dialog of its own, which also shows what GitHub says about a plugin's repository. | Wanted by the owner, after IINA's. The page is for what is installed; the stars and the last push help to choose. |
| I-83 | §1.3, §7.4, §10.9, §11.2, §13, §16, §20 | Google Drive isn't bundled with mpvx. It is an optional plugin like any other, so it has no exceptions: without a sandbox it is `Blocked`, and `browser_cookies` is for official plugins on the signed list instead of bundled ones: mpvx refuses it to unlisted plugins, and `plugin-index.py` signs no list that gives it to any other. mpvx keeps the rule for `gdrive://` addresses, so libraries, histories and playlists stay valid without the plugin. | Owner's decision, 2026-12-28: an open-source player shouldn't ship a proprietary service, and mpvx is easier to test without it. |
| I-84 | §13, §16, §20 | `mpvx-plugin-gdrive` takes the SDK from mpvx's source at a pinned commit. Its tests that need the real host are in its own repository and are built with mpvx's option `MPVX_PLUGIN_SOURCE`, which works for any plugin written in C++. `mpvx_secrets` is a part of `mpvx_plugin` again. | mpvx has no code for Google's service, apart from what old libraries and accounts need: the rule for `gdrive://` addresses, `legacy_drive.cpp`, and the copy of the old settings. |
| I-85 | §10.2 | The sign-in dialog shows the page's link with **Copy link**. If `xdg-open` fails within 10 s, mpvx asks the desktop portal (`OpenURI`) to open a web address. | In a container such as Toolbx, `xdg-open` finds no browser, but the portal opens the host's. Nothing tells mpvx whether a page has really opened, so the link is always there. |
| I-86 | §5.6 | After `player.stop`, `player.play`, `player.next` and `player.previous` go on with the queue. With `load` they still need an open file. `player.next` and `player.previous` say so if there is no such entry. `queue.play` goes to an entry and keeps the queue, and `player.chapters` lists all chapters. | Stop keeps the queue, but a plugin had no way back to it: only `player.open`, which replaces it. At the end of the queue, a plugin was told that all went well. |
| I-87 | §5.6, §7.2 | Plugins with `library.read` see the playlists, and with `player.control` they can play one. IDs of playlists are random, so they are given as they are. Changing one needs a permission of its own (I-89). | Playing a playlist changes only the queue. Editing one changes what the user keeps, and "Control playback" doesn't say that. |
| I-88 | §5.6 | `queue.clear` ends a provisional queue, also if it has only the current entry. `player.open` gives the queue the title of the item. | The list of the folder arrived a moment later and filled the queue again. Without that list, the entry had no title. |
| I-89 | §5.6, §7.2 | Changing playlists has its own permission, `playlists.write`. A plugin names an entry by position and item, so a change by the user in between is noticed. When a plugin deletes a playlist, mpvx shows a message with **Undo**, as for the user's own; the plugin can restore it as well. | Playlists are kept, unlike the queue, so "Control playback" and "See your library" don't cover it. An older mpvx blocks a plugin with this permission (§4.2), so the list must give the right `min_mpvx`. |
| I-90 | §5.6, §7.2 | Marking videos as watched or not has its own permission, `history.write`. It does what the user's own menu does, also while the history isn't recorded. The open video is refused. | Both marks forget the position where the user stopped. The progress of an open video would replace the mark a moment later. |
| I-91 | §5.6 | `player.set_loop` and `player.set_fullscreen` belong to `player.control`. Both set a state instead of toggling it. The loop mode is in `player.status`; whether the window is fullscreen isn't. | They are controls of the player, and nothing is lost. A repeated command must not undo itself. `player.status` is answered without the GUI thread, which alone knows the window. |

A bug in the player that predates plugins was fixed on the way: when one file quickly replaced another, the second one's path was lost, and its progress wasn't saved.
