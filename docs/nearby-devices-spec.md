# Nearby Devices: Pairing, Remote Control, Sync, Streaming & Handoff — Technical Specification (v1)

> **Document Status:** `PROPOSED (Hardened)`, 2026-12-31. Not implemented. Amendments from hardening are tagged **[H-n]** and listed in §12. The product decisions are settled; the open technical checks (A1–A4) are in §18.
> **Related Specs:** [Watch History](watch-history-resume-spec.md) · [Playlists & Queue](playlists-queue-spec.md) · [Android Port](android-port-spec.md) · [Plugin System](plugin-system-spec.md) · [Configuration UI](configuration-ui-spec.md)
> **Target Toolchain & Dependencies:** C++26 (GCC 16; clang-p2996 for Android), `libmpv` 2.5 on the desktop and 2.7 on Android, OpenSSL ≥ 3.5 (`Ssl` and `Crypto`), glaze 9.1.0. Linux: Avahi over D-Bus, through libsystemd. Android: `NsdManager`, API 29+. **New for Android:** OpenSSL and glaze; neither is in that build today (§9).

**Goal:** mpvx on your desktop and phone find each other on the local network. Once paired, they can control each other, share history and playlists, and hand over playback. There is no account and no server.

**How to read this.** Quoted text is the draft, unchanged. Everything under a quote was added by hardening and is binding. Struck-through text no longer applies. "Device" means one mpvx installation, "peer" the other one, and "paired" that both hold each other's key.

---

## 0. Decisions That Shape Everything Else

| # | Question | Decision | Where |
| :--- | :--- | :--- | :--- |
| D1 | What identifies a device? | The SHA-256 of its public key, the *fingerprint*. Never its name or address. | §3.1 |
| D2 | How many connections? | **One TLS connection per pair of devices** carries everything, including video. Either side can dial, so a firewall on one side doesn't break it. | §3.4 |
| D3 | What identifies a video? | A *content ID*: a hash of the size and of samples of the file. | §5.1 |
| D4 | Who wins a sync conflict? | A total order over records, so both devices always reach the same result. | §5.3 |
| D5 | Does the phone serve files too? | **Only videos it has just handed over**, and only if they are in its library. Its library isn't browsable. | §7.4 |
| D6 | Several mpvx windows on one desktop? | One window owns the feature; another takes over when it closes. | §1.4 |
| D7 | One TLS library or two? | **OpenSSL on both.** The mbedTLS in the Android libmpv build isn't used for this. | §9 |

---

## 1. Finding Devices

> - The feature is off by default. While it's on, a device announces its name on the local network (mDNS) and lists the others it sees.
> - Announcements contain no video titles or history.
> - A device that leaves the network is shown as offline.

### 1.1 Settings **[H-1]**
- `config.toml` gets `[devices]` with `enabled` (bool, default `false`) and `name` (text, default empty), on a new Settings page **Devices**. Paired devices and keys are **not** in `config.toml`, because people copy that file between computers.
- While off: no socket is open, nothing is announced or browsed, and no thread runs for this feature.
- Turning it off says goodbye to connected peers, withdraws the announcement and closes the port within 2 s. Pairings are kept.
- An empty `name` uses the host name on Linux and `Build.MODEL` on Android. A name is trimmed; it must be valid UTF-8, 1–63 bytes, with no control or bidirectional-control characters. An invalid name is refused in Settings; one from a peer is replaced by `Unknown device`.

### 1.2 What is announced **[H-2]**

| Field | Value |
| :--- | :--- |
| Service type | `_mpvx._tcp` in `local.` |
| Instance name | The device name. On a conflict the system may rename it, for example to `Desk #2`; mpvx shows the name that was registered. |
| Port | The one in use: 47650, or any free one if that is taken |
| TXT `v` | Protocol version, `1` |
| TXT `id` | First 32 hex digits of the fingerprint |
| TXT `p` | `linux` or `android` |

- Nothing else is announced. A test compares the full set of TXT keys with `{v, id, p}`.
- **The announcement is a hint, never proof.** Anyone on the network can copy a name or an `id`. Trust comes only from §3.
- **Accepted:** everyone on the network can see the device's name, and `id` lets them recognise it later. The Settings text says so.

### 1.3 The list **[H-3]**
- A device is listed once, by `id`, however many addresses it has. Its own announcement is left out.
- **Paired devices are always listed**, as `Connected`, `Connecting`, `Available`, `Offline` or `Needs update`.
- **Unpaired devices** are listed while present. After leaving they show as `Offline` until the page closes, then they are dropped.
- *How soon a device shows as offline.* mDNS alone isn't enough: after a power cut, a service record can stay cached for 75 minutes. So:

| Case | Offline within |
| :--- | :--- |
| Connected peer that turns the feature off or quits | 2 s |
| Connected peer that vanishes (power, Wi-Fi) | 25 s: a ping after 10 s of silence, and the connection ends after 25 s without a byte |
| Unpaired device that vanishes, page open | 70 s: a TCP connect every 30 s with a 5 s limit; two failures in a row |

- At most 64 unpaired devices are listed; further ones are ignored until a place is free.

### 1.4 One owner per desktop user **[H-4]**
Several mpvx windows can run at once and share the same state files. Whoever holds an exclusive `flock` on `<state>/peer/owner.lock` runs this feature; the others try again every 5 s. Remote control and handoff act on the owner's player. History written by another window reaches peers within 30 s.

### 1.5 Platform discovery **[H-5]**
- **Linux:** Avahi on the system bus. Browsers are made with `Server2.ServiceBrowserPrepare`, and `Start` is called only after the signal match is installed; otherwise the first results can be lost. mpvx doesn't run a second mDNS stack: RFC 6762 §15.4 advises one per machine.
- **No Avahi:** the feature can't be turned on, and the page says `Finding devices needs the Avahi service.` mpvx checks again when the page opens. If Avahi stops later, open connections stay, and mpvx announces itself again when Avahi is back.
- **Android:** `NsdManager`. API 34+ uses `registerServiceInfoCallback`. API 29–33 uses `resolveService`, one at a time from a queue, and needs a `MulticastLock` while browsing. Discovery runs only while the app is visible.
- **Network change** (new Wi-Fi, resume from sleep): announce and browse again, and dial paired devices at once.

---

## 2. Pairing, Once per Pair of Devices

> - You pick a device, and both screens show the same six-digit code. Pairing completes only when you confirm on both.
> - If you cancel, the codes differ or time runs out, nothing is saved.
> - Paired devices later reconnect by themselves, even if their network address has changed.
> - "Forget this device" ends its access immediately.

### 2.1 Why the code needs a commitment **[H-6]**
Six digits are only 20 bits. If the code were just a hash of both keys, an attacker in the middle could generate about a million keys until both screens agreed. So the responder first commits to a random value, and only then learns the initiator's. An attacker then gets **one guess per attempt**, a chance of 1 in 1,000,000. ZRTP uses the same construction (RFC 6189 §4.4.1.1).

### 2.2 Exchange
*I* is the device where the user picked the other one, *R* the other. `K` is a 32-byte fingerprint **taken from the TLS connection**, not from a message. `N` is 32 bytes from the system's random generator. `‖` joins bytes. Labels end with one zero byte.

| # | Direction | Message | Then |
| :--- | :--- | :--- | :--- |
| 1 | I → R | `pair.request {name, platform}` | R answers `busy` if §2.5 says so |
| 2 | R → I | `pair.commit {c}` with `c = SHA-256("mpvx-pair-commit-1\0" ‖ K_R ‖ K_I ‖ N_R)` | |
| 3 | I → R | `pair.nonce {n: N_I}` | R shows the code |
| 4 | R → I | `pair.reveal {n: N_R}` | I checks `c`. Wrong: both end with `commit_mismatch`. Right: I shows the code |
| 5 | both | `pair.confirm {}` when the user confirms | |

`code` = the first 8 bytes of `SHA-256("mpvx-pair-code-1\0" ‖ K_I ‖ K_R ‖ N_I ‖ N_R)`, read as a big-endian number, modulo 1,000,000, **padded to six digits**.

**Test vectors** (each value is one byte repeated 32 times):

| `K_I` | `K_R` | `N_I` | `N_R` | Result |
| :--- | :--- | :--- | :--- | :--- |
| `11` | `22` | — | `44` | commitment `24dc0eb98cd1b2bedcb30f99c6ffcc44f32b6a496af58beb6599892a975f4375` |
| `11` | `22` | `33` | `44` | code `728661` |
| `22` | `11` | `33` | `44` | code `041579` (roles matter) |
| `11` | `22` | `06` | `44` | code `010932` (leading zero) |

### 2.3 Completing **[H-7]**
- A device saves the peer once it has **both** its own user's confirmation and the peer's `pair.confirm`. It writes `peers.tsv` durably before it shows `Paired`. If the write fails, pairing fails with `io` and nothing is kept.
- **Losing the connection at the last step** can leave one side paired and the other not. This heals itself: at the next contact the unpaired side answers `not_paired`, the other side deletes its entry and says `<name> is no longer paired`.
- The dialog says what pairing allows: `Paired devices can control playback, and see and change your history and playlists.` The first sync starts right after pairing.
- If a *different* paired device already has this name, the dialog adds `You already have a device with this name.`

### 2.4 States **[H-8]**
Every combination is defined. `—` means ignored: the state stays and there is no error.

| State ↓ / Event → | Start | CodeReady | ConfirmLocal | ConfirmRemote | Cancel | CancelRemote | Timeout | Disconnected | BadPeer |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **Idle** | Exchanging | — | — | — | — | — | — | — | — |
| **Exchanging** | — | ShowingCode | — | Failed `protocol_error` | Failed `cancelled` | Failed `cancelled` | Failed `expired` | Failed `offline` | Failed `commit_mismatch` |
| **ShowingCode** | — | — | LocalConfirmed | RemoteConfirmed | Failed `cancelled` | Failed `cancelled` | Failed `expired` | Failed `offline` | Failed `protocol_error` |
| **LocalConfirmed** | — | — | — | Paired | Failed `cancelled` | Failed `cancelled` | Failed `expired` | Failed `offline` | Failed `protocol_error` |
| **RemoteConfirmed** | — | — | Paired | — | Failed `cancelled` | Failed `cancelled` | Failed `expired` | Failed `offline` | Failed `protocol_error` |
| **Paired** | Exchanging | — | — | — | — | — | — | — | — |
| **Failed** | Exchanging | — | — | — | — | — | — | — | — |

- **"The codes differ"** is something only the user can see, so the dialog has two buttons: `The codes match` and `Cancel`. Neither has the initial keyboard focus.
- `Timeout` fires 60 s after the state became `Exchanging`, on a clock that doesn't jump. A confirmation that arrives at 60 s or later is too late.

### 2.5 Limits on requests **[H-9]**
Anyone on the network can ask to pair, so prompts can't be allowed to pile up.
- One pairing at a time per device. Another request gets `busy`. If two users pick each other's device at the same moment, the request of the smaller fingerprint counts.
- After **3 failed pairings in 10 minutes**, however they failed, incoming requests get `busy` without a prompt until 10 minutes pass or the user opens the Devices page. This also limits guessing (§2.1).
- An incoming request never interrupts playback: a toast appears with a button that opens the dialog. The code is shown only there.
- At most 16 paired devices. The 17th is refused before a code appears: `Forget a device first.`

### 2.6 Reconnecting **[H-10]**
- A paired device is dialled as soon as its `id` is announced, then after 1, 2, 4, 8, 16 and every 30 s while it stays announced. Its last working address is also tried when the feature starts.
- Addresses are tried in parallel, 250 ms apart; the first that completes TLS **with the expected key** wins.
- If both devices dial at once, both keep the connection **dialled by the smaller fingerprint** and close the other one.
- An address is never part of the identity. Another device at a known address fails with `key_mismatch`, and the peer shows as `Offline`.

### 2.7 Forgetting **[H-11]**
In this order: refuse the key in memory; close the connection, which ends its commands, sync, streams and handoffs; write `peers.tsv`. No byte is sent to the peer after the first step, apart from one attempt at `unpaired {}`. All of it takes less than 1 s.
- If the write fails, the key stays refused while mpvx runs, and a message says that the device may come back after a restart.
- History and playlists that were already synced stay on both devices. Up to one player cache of video may still play on the peer.
- A forgotten device can ask to pair again like any other.

---

## 3. Security

> - All traffic between devices is encrypted (TLS 1.3).
> - An unpaired device can only ask to pair.
> - A device whose key doesn't match is refused, even if it has a known name.

### 3.1 Identity **[H-12]**
- An ECDSA P-256 key, made when the feature is first turned on, in `<state>/peer/identity.pem` with mode 0600 in a folder with mode 0700. The certificate is self-signed and carries no name.
- `fingerprint = SHA-256(DER SubjectPublicKeyInfo)`. Names, dates and issuers in certificates are ignored.
- If the file is missing, damaged, or readable by other users, a new key is made, all pairings are dropped, and the page says `This device has a new identity. Pair your devices again.` A damaged file is kept as `identity.pem.broken`.
- If a peer presents **this device's own** fingerprint (a copied home folder), the connection ends and the page offers `Reset identity`.

### 3.2 TLS profile **[H-13]**

| Setting | Value | Why |
| :--- | :--- | :--- |
| Version | 1.3 only, as minimum and maximum | As drafted |
| Client certificate | Always required | Both sides must prove their key |
| Session tickets, resumption, 0-RTT | **Off** (`SSL_CTX_set_num_tickets(ctx, 0)`, no session cache, no early data) | A resumed session skips the certificate, so a forgotten device could get back in. 0-RTT can be replayed. |
| ALPN | `mpvx-peer/1` | No common protocol means `Needs update`, not a broken connection |
| Chain verification | Replaced by the fingerprint check, in client **and** server mode | There is no certificate authority |

- **The client isn't connected when its handshake returns.** In TLS 1.3 the server checks the client's certificate after that. A device counts as connected only after the peer's `hello` arrives.
- Writes must not raise `SIGPIPE`; a peer that vanishes would otherwise end mpvx.

### 3.3 What each peer may do **[H-14]**

| Connection | Allowed | Everything else |
| :--- | :--- | :--- |
| Dialled, and the key isn't the expected one | Nothing | Closed before any message is sent |
| Key not paired | `hello`, `pair.*`, `ping`; JSON up to 4 KiB; closed after 90 s | `not_paired`, then closed |
| Key paired | All methods | — |

- An unpaired peer learns the name, platform and protocol version, all of which are already announced. `hello` has nothing more until the peer is paired.
- At most 4 unpaired connections at once, and 10 s to finish the TLS handshake and `hello`. Further ones are closed.
- The right to call a method is checked for **each message** against the current list of pairings, not once per connection.

### 3.4 Messages **[H-15]**
- A frame is a 4-byte big-endian payload length, a type byte (1 = JSON, 2 = data), and the payload. A zero length, an unknown type or a payload over its limit is `protocol_error` and ends the connection **before the payload is read**.
- **JSON** (up to 1 MiB, valid UTF-8, one object): a request `{"id", "method", "params"}`, an answer `{"id", "result"}` or `{"id", "error": {"code", "message"}}`, or a notification without `id`. IDs are integers from 1 to 2³¹−1, chosen by the sender, and not reused while open. At most 64 open requests per direction; the 65th gets `busy`.
- **Data** (up to 64 KiB + 4): the request ID as 4 bytes, then bytes of the file. JSON goes ahead of waiting data frames, so a stream never delays a pause.
- Unknown fields are ignored. An unknown method gets `unknown_method`, an unknown notification is ignored. Missing fields, wrong types and non-finite numbers get `bad_params`.
- A request is answered within 10 s, or 20 s for `handoff.offer`; after that the caller sees `offline`. **Commands are absolute** ("paused = true", never "toggle"), so sending one again after a timeout is safe. Queue edits carry a revision for the same reason (§4.3).
- Error messages and logs never hold a path. Fingerprints are logged as 8 digits; codes, nonces and keys are never logged.

### 3.5 Local network only **[H-16]**
The draft excludes use over the internet, but a listening socket doesn't know that: with IPv6, a device often has a public address that its router may let through. So an incoming connection is closed before TLS unless the peer's address is link-local, or inside the prefix of one of this device's addresses on an interface that is up and is neither loopback nor point-to-point (VPN, mobile data). Dialling follows the same rule.

---

## 4. Remote Control

> - Each device can show what the other is playing, and control play/pause, seek, volume and the queue.
> - If the connection drops, playback continues and the controls show that the device is offline.

### 4.1 State **[H-17]**
After `playback.watch {on: true}`, the peer sends `playback.state` at once, on every change (at most 4 per second, the last one always sent), and every 5 s while playing. Fields are those of `RemotePlayback` (§16). Between messages, the shown position advances by elapsed time × speed unless paused or buffering, up to the duration. `load: 0` shows `Nothing is playing`.

### 4.2 Commands

| Method | Parameters | Behaviour |
| :--- | :--- | :--- |
| `playback.set_paused` | `paused` | Nothing open: `not_found` |
| `playback.seek` | `load`, `position` | Clamped to [0, duration]. `load` isn't the open video: `stale`, so a late seek never moves the next video |
| `playback.set_volume` | `volume` | Clamped to [0, `volume_max`] **of the device being controlled** |
| `playback.set_muted` | `muted` | |
| `queue.list` | `offset`, `limit` 1–200 | Titles and content IDs, never paths |
| `queue.jump`, `queue.remove` | `revision`, `index` | §4.3 |
| `queue.next`, `queue.previous` | `load` | As the buttons on that device. None left: `not_found` |
| `queue.insert_next`, `queue.append` | `content` | Only a video that device has: otherwise `not_found` |

While a slider is dragged, at most one seek or volume command is sent per 100 ms, and always the final value. With several controllers, commands apply in the order they arrive, and the last one wins.

### 4.3 Queue revisions **[H-18]**
`PlaybackQueue` has a generation, but edits don't identify entries: an index can name another video a moment later. The queue gets a **revision** that grows with every change, including moving to another entry. A command with an old revision gets `stale` and changes nothing; the controller reloads the list. Removing the current entry gets `bad_params`, as `remove_at()` refuses it.

### 4.4 Losing the connection
The device being controlled does nothing: playback, volume and queue stay. The controller shows `<name> is offline`, disables the controls and keeps the last title and position, no longer advancing. Commands without an answer fail with `offline` and are **not** sent again after reconnecting.

### 4.5 A hidden phone **[H-19]**
- Android can freeze an app that isn't visible, and Android 17 silences background audio without a suitable foreground service, whatever API the app targets. The phone can therefore be controlled while mpvx is **visible (including picture-in-picture) or `PlaybackService` is running**.
- When neither is true any more, the phone says goodbye in `onStop` and shows as `Offline`. If a command still arrives, starting playback gets `not_now`.
- Volume here is mpv's own. The phone's system volume isn't touched.

---

## 5. History and Playlists

> - Positions, watched status and playlists sync when devices connect, and while they stay connected.
> - If both changed the same history entry, the newest change wins. Deletions sync too.
> - Videos are matched by content, not by name or path. One that can't be matched stays on its own device.

### 5.1 Content ID **[H-20]**
Today a local video's history key is its **path**, so nothing in mpvx can match videos across devices yet. The content ID is new:

`content ID` = the first 32 hex digits of `SHA-256("mpvx-content-1\0" ‖ size as 8 bytes, little-endian ‖ samples)`, with these samples:
- Up to 2 MiB (2,097,152 bytes): the whole file.
- Larger: the first 256 KiB, then 64 KiB at each offset `floor(i × size / 7)` rounded down to 4096 for i = 1…6, then the last 256 KiB.

| File | Content ID |
| :--- | :--- |
| `abc` (3 bytes) | `6fb7b752134baa62b7c74ec079d147ea` |
| 2,097,152 bytes, byte *i* = `(31·i + (i >> 8)) mod 256` | `1d82c1423645f3c0fa464e9d314fb56c` |
| 2,097,153 bytes, same pattern | `15861796ee6421726f2299a92ba76dfd` |
| 6,291,456 bytes, same pattern | `4bb733b45073841c2db3b9b8e0186a3d` |

- **At most 2 MiB is read per video** (896 KiB for larger ones), so a large library can be indexed on a phone. The price: two files of the same size that differ only between the samples count as the same video. The content ID decides what matches; it is **not** a security check.
- Another encode, or a file whose tags were edited, is another video.
- An empty file has no content ID. A file that changes while it is read (size or time differ before and after), or that changed in the last 10 s, is tried again later.
- **Indexed:** videos in local library folders, and local files outside them that have a history or playlist entry. This runs in the background at low priority, only while the feature is on, and pauses during playback on Android. Results are kept in `<cache>/content-ids.tsv` by path, size and modification time.
- Plugin videos (`gdrive://…`) and web addresses have no content ID, so they aren't synced in v1.

### 5.2 What syncs, and when **[H-21]**
- After connecting, each side sends `sync.hello {now, history}` and then everything it has: `sync.history` and `sync.playlists`, in pages of at most 1000 records and 1 MiB, the last with `done: true`. After that it sends changes: within 1 s for pause, stop, completion, watched marks, deletions and playlist edits, and every 5 s for a position that moves.
- **The full exchange happens at every connection.** 10,000 entries are about 1.5 MB. There is no cursor that could get out of step.
- A peer ignores a record whose content ID it doesn't have, and doesn't store it. If that video arrives later, the next full exchange brings the record; a new video in the index asks for one with `sync.full`, at most once a minute.
- A device passes on what it merged from others. With A–B and B–C paired, A's history reaches C. **Accepted;** the pairing dialog's text covers it.
- `library.record_watch_history = false` on either side: no history goes in either direction. Playlists still sync.
- An incoming record never moves, pauses or restarts a video that is open.

### 5.3 Which history record wins **[H-22]**
"The newest change wins" doesn't say what happens on a tie, and history times are whole seconds. Records for one content ID are ordered by the first difference in:

1. later `changed_at`
2. deleted before not deleted
3. watched before not watched
4. larger position, then larger duration

Merging is therefore commutative, associative and idempotent, so the order of messages doesn't matter.

**A new local change always beats what it replaces**: its time is `max(now, replaced time + 1)`. Without this, a device whose clock is a minute behind could never change an entry that came from the other one. This applies to `record_progress`, `record_completed`, `mark_watched` and `remove_entry`.

### 5.4 Clocks **[H-23]**
- If the clocks in `sync.hello` differ by **more than 300 s**, neither history nor playlists sync, and both devices say `The clocks of these devices differ. Set the time automatically on both.` Everything else works. mpvx compares them again every 60 s.
- Before sending, a device changes its own times that are more than 300 s in the future to now. They come from a clock that was once wrong and would otherwise win forever.
- A received record more than 600 s in the future, or with a time ≤ 0, is dropped and counted.

### 5.5 Deletions **[H-24]**
The history file keeps no trace of a deleted entry, so today a deletion would come back at the next sync. `<state>/history-deleted.tsv` keeps the content ID and the time for 90 days, the same as playlists.

| Action | Synced as a deletion? |
| :--- | :--- |
| Mark as unwatched, remove from history | **Yes** |
| Clear watch history | **Yes**, for every entry with a content ID. The confirmation adds `Also on your paired devices.` |
| *Prune missing history* | **No.** The file is missing only here |
| Dropping the oldest entries at the history limit | **No.** The other device may have a higher limit |
| Entry gone without a trace (older mpvx, edited file) | **No** |

- `WatchHistoryStore` treats the first four alike today (`deleted_keys_`). They must become distinguishable.
- A device that was away for more than 90 days can bring a deleted entry back. **Accepted**, as in the Playlists Spec §10.4.

### 5.6 Files **[H-25]**
- **`watch-history.tsv` keeps its format.** Its parser rejects lines with a sixth column, so adding one would make an older mpvx drop the user's whole history. Everything new goes into separate files.
- `history-deleted.tsv` uses the same lock and is written before `watch-history.tsv`. After a crash in between, the deletion is applied again at the next start.
- A damaged `history-deleted.tsv` is renamed to `.broken` and starts empty. A damaged content index is rebuilt.

### 5.7 Copies of a video **[H-26]**
Two local files can have the same content.
- *Sending:* the winning record of all of them, by §5.3.
- *Receiving:* it goes to every copy that has a history entry; if none has, to the first path in byte order.
- *Deleting* one deletes the entries of all of them. Otherwise the remaining copy would bring the entry back.

### 5.8 Playlists **[H-27]**
Uses the merge rules of the Playlists Spec §10.4 (`removed`, `order`, `renamed_at` lines), which aren't implemented yet, with these corrections:

| Topic | Rule |
| :--- | :--- |
| Entries | Matched by entry ID. An entry is in the playlist if `added_at > removed_at`, each being the largest seen. |
| **Undo of Remove** | ~~Tombstones always win (§10.4).~~ `restore_entry()` reuses the entry ID, so an undone removal would vanish at the next sync. Restoring sets `added_at = max(now, removed_at + 1)`. |
| Order | The larger pair (`order_at`, `order`) per entry; sorted by `order`, then entry ID |
| Order key | 1–64 characters of `0-9A-Za-z`, compared as bytes, not ending in `0`. If no key fits between two neighbours, the whole playlist gets new keys. |
| Name | The larger pair (`renamed_at`, `name`) |
| Deleting a playlist | `<data>/playlists/deleted.tsv` keeps ID and time for 90 days. The playlist exists if `changed_at > deleted_at`, so a later edit elsewhere, or Undo, brings it back. |
| Emptying the trash after 30 days | Not a deletion. It already happened. |
| Read-only playlist (newer format) | Neither sent nor changed |
| Limits (10,000 entries, 1,000 playlists) | What doesn't fit is left out in ID order, with one message. Nothing local is removed. |

**Entries that can't be matched.** The draft says they stay on their own device; the Playlists Spec §10.5 wants them shown as unavailable. **The draft wins here:**
- They aren't added on the other device, which shows `3 videos are only on <name>` under the playlist.
- **A missing entry never means "removed".** Only `removed_at` does. Reordering the shorter playlist on the phone therefore doesn't delete anything on the desktop.
- A playlist without any match isn't created. A playlist that is really empty is.

---

## 6. Streaming

> - The desktop's library appears as a source on the phone. Videos play with seeking, without being copied first.
> - Only videos in the library can be reached, never other files.
> - If the desktop goes offline, the phone says so and keeps the position.

### 6.1 The source **[H-28]**
- Each paired desktop is a `LibrarySource` on the phone, named after the device. It isn't written to `library.roots`.
- **Addresses:** `mpvxpeer://<device>/file/<content ID>` and `mpvxpeer://<device>/folder/<folder ID>`, where `<device>` is 32 hex digits. History key: `mpvxpeer:<content ID>`. This fits the existing `SchemeRule` form, as a built-in rule that no plugin can take. Older versions keep such history lines, because they keep keys of unknown schemes.
- A streamed video's history counts as an entry for its content ID, so it reaches the desktop's own file by itself.

| Method | Answer |
| :--- | :--- |
| `library.list {folder, cursor, limit ≤ 500}` | Folders `{folder, name}` and videos `{item, content?, title, duration?, size}`. `folder: ""` lists the shared folders |
| `library.identify {item}` | `{content}`, computed now if needed |
| `library.thumbnail {content}` | The JPEG or PNG the desktop has cached, up to 512 KiB, or `not_found`. None is made on request |
| `stream.open {content}` | `{stream, size}` |
| `stream.read {stream, offset, length ≤ 1 MiB}` | Data frames, then `{length}`. Shorter only at the end of the file |
| `stream.close {stream}` | |

- Folder and item IDs are random-looking values (HMAC of the path with a key made at each start). Nothing the phone receives holds a path of the desktop; it does see folder and file **names**.
- The phone doesn't grab frames or probe covers over the network for these videos (`allow_frame_grab()` is false).

### 6.2 What can be reached **[H-29]**
A request names a content ID, never a path, so path traversal has nothing to work on. For each `stream.open`, the desktop:
1. finds the path in its own index; unknown: `not_found`
2. opens it read-only, and requires a regular file with a video extension (the library's own filter)
3. asks the system for the **real path of the open file** (`/proc/self/fd/N`), and requires it to be inside the real path of a current local library folder
4. compares size and time with the index; if they changed, it computes the content ID again and requires the same one

- Checking the open file, not the name, closes the gap in which a name could be exchanged for a link.
- **Symbolic links:** today a link inside a library folder shows up in shelves although its target can be anywhere. Such a video plays locally but isn't served.
- Removing a library folder ends its streams within 1 s.
- **External subtitle files aren't served**, because the draft allows only videos. Embedded subtitles work. **(owner, Q2)**
- At most 4 open streams per peer, and 4 unanswered reads per stream. More get `busy`.

### 6.3 Playing **[H-30]**
- mpv reads through `mpv_stream_cb_add_ro`, with `seek`, `size` and `cancel`. Callbacks never call libmpv, which its header forbids because it deadlocks.
- Offsets past the end give 0 bytes. An offset or length below 0 gets `bad_params`.

### 6.4 The desktop goes offline **[H-31]**
**mpv reports a stream that breaks off as the end of the file.** Without care, mpvx would then mark a half-watched video as watched, sync that to the desktop, and start the next one. `app_run.cpp` already prevents this for plugin streams (`stream_broke`); peer streams must be part of that check.

| Moment | What happens |
| :--- | :--- |
| Connection lost | The player keeps going from its cache, then buffers. mpvx reconnects and reads on from the same offset. |
| Back within 30 s | Playback continues by itself |
| After 30 s without a byte | Paused at the last position: `<name> is offline`. The position is saved. The video isn't marked as watched, and Autoplay doesn't start. |
| Later | The source shows `Offline`. **Play** opens the video again at the saved position. |
| The file is gone or changed when reading on | `This video is no longer on <name>.` The position is kept. |

---

## 7. Continue on Another Device

> - One action moves the video, position and queue to the other device, and the first one pauses.
> - The other device uses its own copy if it has one, and otherwise streams it.
> - If it can't play the video, the first device carries on and shows why.

### 7.1 Sequence **[H-32]**
*S* has the video, *T* takes over. S must not pause before T is ready, or a failure would interrupt the user.

| # | Step |
| :--- | :--- |
| 1 | S sends `handoff.offer {handoff, video, position, duration, queue, index}` and **keeps playing** |
| 2 | T saves the position of its own open video, opens the new one **paused** at `position`, and waits until the file is loaded |
| 3 | T answers `{}`. On an error, or after 15 s, it answers with the reason (§7.3) |
| 4 | S pauses, reads its exact position, and sends `handoff.commit {handoff, position, paused}` |
| 5 | T seeks if it is more than 1 s off, plays (unless `paused`), and answers `{}` |

- `paused` is whether S was paused before step 4. A paused video stays paused on T.
- S's queue stays as it was, so the user can carry on there.
- T takes no confirmation; pairing already allows control. T's volume, speed and loop mode stay its own.

### 7.2 When something breaks

| Situation | S | T |
| :--- | :--- | :--- |
| T answers with an error | Never paused; shows the reason | Opens its earlier video again, paused at its position |
| Connection lost before the commit is sent | Never paused; `<name> is offline` | No commit for 10 s: as above |
| No answer to the commit within 5 s | **Plays on**, and shows `<name> didn't answer` | If the commit arrived, it plays as well |
| User seeks, or opens another video, during steps 1–3 | A seek: step 4 sends the new position. Another video: sends `handoff.cancel` | On cancel: as for an error |
| User opens a video on T during steps 2–4 | Gets `cancelled`, carries on | The user's choice stays |
| A second handoff while one runs | `busy` | `busy` |
| Both devices offer at once | The offer of the smaller fingerprint counts; the other gets `busy` | |

Both devices playing for a moment, in the third row, is **accepted**: losing playback on both would be worse.

### 7.3 Finding the video on T **[H-33]**

| The video on S | T uses | Otherwise |
| :--- | :--- | :--- |
| Has a content ID | 1. its own file with this ID, 2. a stream from S if S can serve it (§6.2) | `not_in_library`: `This video isn't in the library of <name>, so it can't be streamed.` |
| Is streamed from T | T's own file | `not_found` |
| `http://`, `https://` | The same address | `unsupported` if it needs yt-dlp and T has none (Android) |
| Plugin address | The same address, if T has the plugin and access | `unsupported`: `<name> can't open videos from <plugin>.` |

"Can play" means: the file loaded within 15 s, and if it has a video track, one is selected. mpvx doesn't measure whether T is fast enough; converting is excluded.

**Queue:** each entry is found by the same rules, without opening it. Entries that can't be found are left out: `2 videos couldn't be moved.` At most 1,000 entries are sent, a window around the current one.

### 7.4 From the phone to the desktop **[H-34]**
§6 only makes the *desktop's* library available, but §7 needs the opposite too: a video that exists only on the phone must stream **from the phone**.
- The phone serves exactly the videos of its latest handoff that are in its library. Everything else gets `not_found`, and `library.list` gets `unknown_method`.
- This ends when the desktop has closed its last stream for 60 s, at the next handoff, or when either device forgets the other.
- Android must not freeze the phone meanwhile. A foreground service of type `connectedDevice` with a notification (`Playing on <name>`, **Stop**) starts while the app is still visible. `dataSync` would be stopped after 6 hours a day.
- If the service can't start, the handoff fails with `not_now`, and the phone carries on.

---

## 8. Not Included

> Not included: use over the internet, sync through a cloud service, playing in step on several devices, and converting videos for weaker devices.

**Also not in v1 [H-35]:** connecting by typing an address, fetching playback *from* the other device, browsing the phone's library, permissions per device, syncing settings, syncing plugin videos and web addresses, and external subtitle files.

---

## 9. Architecture and Build **[H-36]**

- `mpvx_peer` (`src/peer/`) with `include/mpvx/peer.hpp` as its only public header, behind `MPVX_ENABLE_PEERS` (default `ON`). It doesn't depend on `mpvx_plugin`, which Android builds without.
- **One new thread** does all sockets, TLS and timers. File reads and hashing run on a small pool of 2. The GUI thread never waits for a peer. mpv's callback threads wait only for stream data, and `cancel` ends that wait.
- **Discovery is a port** (`src/platform/{linux,android}/`), so tests can replace it.
- **OpenSSL on Android.** The Android Port Spec §4.3 says to reuse the OpenSSL from the mpv-android build. **There is none**: that build uses mbedTLS 3.6.8, whose branch is maintained only until March 2027. OpenSSL 3.5 (LTS until 2030-04-08) is built as a static library instead and pinned in `android/toolchain.env`.
- **OpenSSL on the desktop** is the system's, 4.0.3 here. Only functions that exist in both 3.5 and 4.x are used; 4.0 made some return values `const`.
- **Android manifest:** `CHANGE_WIFI_MULTICAST_STATE`, `ACCESS_NETWORK_STATE`, `FOREGROUND_SERVICE_CONNECTED_DEVICE`, and the new service.

### 9.1 Android 17 **[H-37]**
- mpvx targets API 36 now, and local network access is open there. **From target API 37 it is blocked until the user grants `ACCESS_LOCAL_NETWORK`**, and Google Play requires that target from August 2027. Blocked TCP connections just time out, so mpvx must check the permission, not the error.
- The permission is requested when the user turns the feature on, only when targeting 37 or later. Refused: the feature stays off, with a link to the system settings. Withdrawn later: it turns off at the next start with a message.

### 9.2 Files

| File | Content | If it is damaged |
| :--- | :--- | :--- |
| `<state>/peer/identity.pem` | Private key and certificate, 0600 | §3.1 |
| `<state>/peer/peers.tsv` | Fingerprint, name, platform, paired at, last address; 0600 | Renamed `.broken`; all devices must be paired again |
| `<state>/peer/owner.lock` | Empty | Made again |
| `<state>/history-deleted.tsv` | Content ID, time | §5.6 |
| `<data>/playlists/deleted.tsv` | Playlist ID, time | Renamed `.broken`; starts empty |
| `<cache>/content-ids.tsv` | Path, size, time, content ID | Rebuilt |

All are written atomically, and none is ever truncated in place. **[H-38] A new phone must not inherit the old one's key.** `allowBackup="false"` is set, but Android documents that it doesn't stop direct phone-to-phone transfers for apps targeting API 31 or later. `dataExtractionRules` must exclude `state/peer/` from `device-transfer` and `cloud-backup`.

---

## 10. Limits and Times

| What | Value | What | Value |
| :--- | :--- | :--- | :--- |
| Paired devices | 16 | TLS handshake and `hello` | 10 s |
| Unpaired connections | 4 | TCP connect | 5 s |
| Pairing | 60 s | Request / handoff offer | 10 s / 20 s |
| JSON frame, paired / unpaired | 1 MiB / 4 KiB | Ping after / dead after | 10 s / 25 s |
| Data frame | 64 KiB + 4 | Stream retry | 30 s |
| Streams per peer / reads per stream | 4 / 4 | Clock difference | 300 s |
| Queue in a handoff | 1,000 | Deletions kept | 90 days |

---

## 11. Phases

| Phase | Content | Done when |
| :--- | :--- | :--- |
| **0. Checks** | A1–A4 in §18 | Each has a recorded result |
| **1. Base** | Identity, TLS, framing, discovery, pairing, Devices page | Desktop and phone pair, reconnect after an address change, and forget |
| **2. Remote control** | §4 | Both directions, on the reference phone |
| **3. Sync** | Content IDs, history, deletions, playlists | Two devices converge in the property tests and on real files |
| **4. Streaming** | §6 | 1080p plays and seeks over Wi-Fi; switching the desktop off keeps the position |
| **5. Handoff** | §7 | All rows of §7.2 |

---

## 12. Hardening Change Log

Reviewed 2026-12-31 against the code on `feat/plugin-queue-and-playlists`, the installed libraries and official documentation. **No requirement of the draft was removed.**

| Tag | Section | What changed | Why |
| :--- | :--- | :--- | :--- |
| H-1 | §1.1 | Settings, names, what "off" means | Undefined |
| H-2 | §1.2 | Exact announcement | "No titles or history" wasn't testable; names can be faked |
| H-3 | §1.3 | How fast a device shows as offline | mDNS alone can take 75 minutes |
| H-4 | §1.4 | One owner among several windows | They share state files and would compete |
| H-5 | §1.5 | Avahi, `NsdManager`, no Avahi | Platform rules; losing the first results |
| H-6 | §2.1, §2.2 | Commitment before the code | **Security gap:** a plain six-digit code can be forged in about a million tries |
| H-7 | §2.3 | Saving, half-finished pairings, dialog text | "Only when you confirm on both" can't be atomic over a network |
| H-8 | §2.4 | Complete state table | Undefined combinations |
| H-9 | §2.5 | Limits on requests | Anyone on the network could flood the user with prompts, or keep guessing |
| H-10 | §2.6 | Dialling, back-off, two connections | Undefined |
| H-11 | §2.7 | What "immediately" means | Open streams and failed writes were undefined |
| H-12 | §3.1 | Key, storage, damaged or copied key | Undefined |
| H-13 | §3.2 | No resumption or 0-RTT; when a client is connected | **Security gap:** a resumed session could let a forgotten device back in |
| H-14 | §3.3 | Rights per connection | "Can only ask to pair" needed a list |
| H-15 | §3.4 | Framing, limits, errors, repeats | Undefined |
| H-16 | §3.5 | On-link addresses only | **Security gap:** with IPv6, the port could be reachable from the internet |
| H-17 | §4.1, §4.2 | State and commands | Undefined |
| H-18 | §4.3 | Queue revisions | An index could remove or play the wrong video |
| H-19 | §4.5 | Hidden phone | Android freezes hidden apps; Android 17 silences background audio |
| H-20 | §5.1 | Content ID, with test vectors | Local history is keyed by path today |
| H-21 | §5.2 | Full exchange, paging, history turned off | Undefined |
| H-22 | §5.3 | Order for ties; later than what it replaces | "Newest wins" could end differently on each device |
| H-23 | §5.4 | Clock check | One wrong clock would win forever |
| H-24 | §5.5 | What counts as a deletion | **Data loss:** pruning on the phone would have deleted the desktop's history |
| H-25 | §5.6 | History file unchanged | **Data loss:** older versions would drop every line |
| H-26 | §5.7 | Several copies of a video | Deleted entries would come back |
| H-27 | §5.8 | Playlist rules | **Corrected** Playlists Spec §10.4: Undo was lost. Settled the conflict with its §10.5 |
| H-28 | §6.1 | Addresses, methods, no paths | Undefined |
| H-29 | §6.2 | Check of the open file; links | A link in the library could expose any file with a video name |
| H-30 | §6.3 | mpv callbacks | Would deadlock |
| H-31 | §6.4 | Broken streams | **Data loss:** would mark the video as watched and play the next |
| H-32 | §7.1, §7.2 | Two steps; every failure | "The first one pauses" and "the first carries on" need an order |
| H-33 | §7.3 | How T finds the video, and the reasons | Undefined |
| H-34 | §7.4 | The phone serves handed-over videos | **Contradiction:** §6 streams only from the desktop, §7 needs both directions |
| H-35 | §8 | More exclusions | So that they aren't assumed |
| H-36 | §9 | Modules, threads, OpenSSL on Android | **Corrected** Android Port Spec §4.3: that build has no OpenSSL |
| H-37 | §9.1 | Local network permission | Needed from target API 37 |
| H-38 | §9.2 | Key excluded from phone-to-phone transfer | **Security gap:** two phones would share one identity |
| H-39 | §18 | Q1–Q5 decided by the owner | All as the spec already had them |

---

## 13. Verified Facts

All checked 2026-12-31. "Local" means read or run on this machine; "—" means the source has no date or none applies.

| Claim | Status | Source | Applies to | Doc date | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- |
| All traffic can be limited to TLS 1.3 with client certificates | Verified | `/usr/include/openssl/ssl.h` (`SSL_CTX_set_min_proto_version`, `SSL_CTX_set_verify`) | OpenSSL 4.0.3 | — | Local |
| Tickets can be switched off with `SSL_CTX_set_num_tickets(ctx, 0)`; default 2 | Verified | `SSL_CTX_set_num_tickets(3)` | OpenSSL 4.0.3 | — | Local manual |
| `SSL_CTX_set_cert_verify_callback` replaces verification; in client mode its result is ignored with `SSL_VERIFY_NONE` | Verified | `SSL_CTX_set_cert_verify_callback(3)` | OpenSSL 4.0.3 | — | So both sides must set `SSL_VERIFY_PEER` |
| 0-RTT data has no built-in replay protection | Verified | [RFC 8446 §8](https://www.rfc-editor.org/rfc/rfc8446.txt) | TLS 1.3 | 2018-08 | |
| The client's certificate is sent after the server's messages | Verified | [RFC 8446 §2](https://www.rfc-editor.org/rfc/rfc8446.txt) | TLS 1.3 | 2018-08 | Basis of §3.2 "not connected yet" |
| Committing to a value first limits an attacker to one guess | Verified | [RFC 6189 §4.4.1.1](https://www.rfc-editor.org/rfc/rfc6189.txt) | ZRTP | 2011-04 | Same principle, another protocol |
| Records other than host records typically live 75 minutes; a clean exit should send a goodbye | Verified | [RFC 6762 §10](https://www.rfc-editor.org/rfc/rfc6762.txt) | mDNS | 2013-02 | |
| One mDNS stack per machine is recommended | Verified | [RFC 6762 §15.4](https://www.rfc-editor.org/rfc/rfc6762.txt) | mDNS | 2013-02 | |
| Instance name ≤ 63 bytes; service name ≤ 15 characters | Verified | [RFC 6763 §7.2](https://www.rfc-editor.org/rfc/rfc6763.txt), [RFC 6335 §5.1](https://www.rfc-editor.org/rfc/rfc6335.txt) | DNS-SD | 2013-02, 2011-08 | |
| `mpvx` isn't a registered service name; ports 47625–47805 are unassigned | Verified | [IANA registry](https://www.iana.org/assignments/service-names-port-numbers/service-names-port-numbers.xhtml) | — | — | Registering `mpvx` is optional |
| Avahi has `EntryGroup.AddService`, `Server2.ServiceBrowserPrepare` and `ServiceBrowser.Start` | Verified | Installed D-Bus files; the running daemon | Avahi 0.8, 0.9-rc2 | — | Reachable from the toolbox container |
| Fedora Workstation's firewall accepts TCP and UDP 1025–65535; firewalld's `public` zone doesn't | Verified | [Fedora zone file](https://src.fedoraproject.org/rpms/firewalld/raw/rawhide/f/FedoraWorkstation.xml), [firewalld](https://raw.githubusercontent.com/firewalld/firewalld/main/config/zones/public.xml) | Rawhide, `main` | — | Why either side may dial (D2) |
| A custom mpv stream may block, supports seek, size and cancel, and must not call libmpv | Verified | Installed `stream_cb.h` | libmpv 2.5 | — | The header calls this API "not stable yet" |
| A stream that breaks off looks like the end of the file | Verified | `src/app/app_run.cpp:899` | mpvx | — | Handled there for plugins only |
| Local history is keyed by path; deletions leave no trace; extra columns are rejected | Verified | `src/watch_history.cpp:130`, `:532`, `:172` | mpvx | — | |
| Android libmpv build contains OpenSSL | **Corrected** | `.deps/android/mpv-android/buildscripts/include/depinfo.sh` | mpv-android `1d3d90ab` | — | mbedTLS 3.6.8 |
| `allowBackup="false"` keeps files off a new phone | **Corrected** | [Auto Backup](https://developer.android.com/identity/data/autobackup) | API 31+ | 2026-12-15 | Doesn't cover phone-to-phone transfer |
| `ACCESS_LOCAL_NETWORK` is needed from target API 37, for TCP in and out, and mDNS; TCP fails by timeout | Verified | [Local network permission](https://developer.android.com/privacy-and-security/local-network-permission) | Android 17 | 2026-12-04 | Runtime permission, group `NEARBY_DEVICES` |
| Android 17 silences background audio without a foreground service, for every target API | Verified | [Background audio](https://developer.android.com/about/versions/17/changes/bg-audio) | Android 17 | 2026-12-24 | Without an error message |
| `connectedDevice` needs one of several permissions, such as `CHANGE_WIFI_MULTICAST_STATE`, and no time limit is listed for it | Verified | [Service types](https://developer.android.com/develop/background-work/services/fgs/service-types), [Timeouts](https://developer.android.com/develop/background-work/services/fgs/timeout) | API 34+ | 2026-12-24 | `dataSync`: 6 h in 24 h |
| `resolveService` is deprecated from API 34, where `registerServiceInfoCallback` replaces it | Verified | [NsdManager](https://developer.android.com/reference/android/net/nsd/NsdManager) | API 34 | 2026-12-17 | |
| Only one `resolveService` can run at a time on API 29–33 | **Unverified** | Not in the documentation | API 29–33 | — | Harmless: the queue in §1.5 works either way |
| Google Play requires target API 37 from August 2027 | Verified | [Android Developers Blog](https://developer.android.com/blog/posts/google-play-adaptive-quality-standards) | Google Play | — | No exact day given |
| A `connectedDevice` service keeps Wi-Fi throughput up with the screen off | **Unverified** | — | Android 10–17 | — | Check A1 |
| glaze 9.1.0 compiles with clang-p2996 | **Unverified** | — | Android toolchain | — | Check A3 |

---

## 14. Dependency Risk

| Dependency | Pinned / installed | Latest | Supported? | Ends | Changes that matter | Stale-risk? |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **OpenSSL, desktop** | 4.0.3 (Fedora package) | 4.1.1; 4.0.4 in this series | Yes | **4.0: 2027-05-14** | 4.0 made X.509 return values `const` | No |
| OpenSSL, Android (new) | 3.5.x, to be pinned | 3.5.10 | Yes, LTS | 2030-04-08 | — | No |
| mbedTLS, Android | 3.6.8 | 4.3.0 | Yes | **2027-03** | Not used by this feature, but libmpv's HTTPS uses it | No |
| Avahi | 0.8 daemon, 0.9-rc2 package | 0.8 (2020) is the last final release | Slowly maintained | — | — | **Yes** |
| libmpv `stream_cb` | 2.5 / 2.7 | — | Yes | — | Marked "not stable yet"; plugins use it already | No |
| glaze | 9.1.0 | 9.1.0 | Yes | — | — | No |
| Android platform | target 36 | 37 | Yes | **Play requires 37 from 2027-08** | §9.1 | No |

**⚠ Three dates fall in 2027.** *March:* the mbedTLS 3.6 branch ends; follow mpv-android's move to a newer one. *May:* OpenSSL 4.0 ends; Fedora is expected to move on, and mpvx uses only functions that 3.5 and 4.x share. *August:* target API 37; §9.1 covers it, so the permission code is part of phase 1 even though it stays inactive until then.

---

## 15. Edge Cases

| ID | Area | Input / condition | Expected behaviour | Source |
| :--- | :--- | :--- | :--- | :--- |
| E1 | Finding | Two devices with the same name | Both listed; told apart by `id` | §1.3 |
| E2 | Finding | TXT without `id`, or not 32 hex digits | Not listed | §1.2 |
| E3 | Finding | TXT `v` is `2` | `Needs update`; not dialled | §1.2 |
| E4 | Finding | Port 47650 taken | A free port is used and announced | §1.2 |
| E5 | Finding | Name of 63 bytes / 64 bytes / only spaces / with U+202E | Accepted / refused / refused / refused | §1.1 |
| E6 | Pairing | Code starts with zeros | Six digits, such as `010932` | §2.2 |
| E7 | Pairing | `pair.reveal` doesn't fit the commitment | `commit_mismatch` on both; no code on I; nothing saved | §2.2 |
| E8 | Pairing | `pair.confirm` before the code is ready | `protocol_error`; nothing saved | §2.4 |
| E9 | Pairing | Confirmed at 59.9 s / at 60.0 s | Paired / `expired` | §2.4 |
| E10 | Pairing | Both users pick each other at once | The request of the smaller fingerprint counts; the other gets `busy` | §2.5 |
| E11 | Pairing | 4th request after 3 failures | `busy`, no prompt | §2.5 |
| E12 | Pairing | Disk full while saving | `io` on that side; the other side is corrected at the next contact | §2.3 |
| E13 | Pairing | 17th device | Refused before a code is shown | §2.5 |
| E14 | Security | Unpaired peer calls `library.list` | `not_paired`, then closed; no names leak | §3.3 |
| E15 | Security | Known name and `id`, wrong key | Dialling: `key_mismatch`, no message sent. Incoming: treated as unpaired | §3.3 |
| E16 | Security | Peer offers only TLS 1.2 | Handshake fails | §3.2 |
| E17 | Security | Forgotten device tries to resume a session | Impossible: no tickets; a full handshake gives `not_paired` | §3.2 |
| E18 | Security | Length field `0xFFFFFFFF` | `protocol_error` without allocating the memory | §3.4 |
| E19 | Security | Peer address `2001:db8::1` outside every local prefix | Closed before TLS | §3.5 |
| E20 | Security | Peer has this device's own key | Closed; page offers `Reset identity` | §3.1 |
| E21 | Control | Seek with an old `load` | `stale`; the new video doesn't move | §4.2 |
| E22 | Control | Seek to −5, to duration + 100, to NaN | 0, duration, `bad_params` | §4.2 |
| E23 | Control | Volume 150 on a device with a maximum of 100 | 100 | §4.2 |
| E24 | Control | `queue.remove` with an old revision / of the current entry | `stale` / `bad_params`; queue unchanged | §4.3 |
| E25 | Control | Peer vanishes during a command | `offline`; not repeated after reconnecting | §4.4 |
| E26 | Control | Play command to a hidden phone without its service | `not_now`; stays paused | §4.5 |
| E27 | Sync | Same second: one watched, one deleted | Deleted, on both | §5.3 |
| E28 | Sync | Local change with a clock 60 s behind the entry | Time is entry + 1; the change wins | §5.3 |
| E29 | Sync | Clocks differ by 300 s / 301 s | Syncs / doesn't, with a message | §5.4 |
| E30 | Sync | Pruning on the phone | Desktop history unchanged | §5.5 |
| E31 | Sync | History limit 100 against 10,000 | Nothing is deleted on the larger side | §5.5 |
| E32 | Sync | Connection lost after page 3 of 10 | Pages 1–3 stay; the next connection starts over; same final result | §5.2 |
| E33 | Sync | Same page twice | No change the second time | §5.3 |
| E34 | Sync | Incoming position for the video that is playing | Stored; playback doesn't move | §5.2 |
| E35 | Sync | Files of 0 bytes, 2 MiB, 2 MiB + 1 | No ID, whole file, samples | §5.1 |
| E36 | Sync | Removing a playlist entry, syncing, then Undo | The entry returns on both | §5.8 |
| E37 | Sync | Playlist of 10, phone has 3, phone reorders | Desktop keeps all 10; the 3 move | §5.8 |
| E38 | Sync | Playlist deleted on A, edited later on B | Exists on both | §5.8 |
| E39 | Streaming | A link `film.mkv` in the library to `/etc/passwd` | `not_found` | §6.2 |
| E40 | Streaming | File exchanged for a link between the check and opening | `not_found`: the open file is what's checked | §6.2 |
| E41 | Streaming | Library folder removed during playback | Stream ends within 1 s; `not_found` | §6.2 |
| E42 | Streaming | Read at the size / past it / at −1 | 0 bytes / 0 bytes / `bad_params` | §6.3 |
| E43 | Streaming | Desktop away for 29 s / for 31 s | Continues / paused, position kept, **not watched**, no Autoplay | §6.4 |
| E44 | Streaming | 5th stream of a peer | `busy` | §6.2 |
| E45 | Handoff | Position below the "start saving" threshold (10 s) | Continues at 10 s: the position travels in the message | §7.1 |
| E46 | Handoff | T can't open the video | S never pauses; T returns to its earlier video | §7.2 |
| E47 | Handoff | The answer to the commit is lost | S plays on; both may play | §7.2 |
| E48 | Handoff | Lone file on the phone, outside its library | `not_in_library`; the phone plays on | §7.3 |
| E49 | Handoff | Desktop asks the phone for another library video | `not_found` | §7.4 |
| E50 | General | Feature turned off during any of these | Every open request ends with `offline`; port closed in 2 s | §1.1 |

---

## 16. Interface Stubs

Declarations for `include/mpvx/peer.hpp`, checked with GCC 16.2.1 (`-std=c++26 -freflection -Wall -Wextra -Wpedantic -Wshadow -Wconversion`), without warnings. For the red phase, bodies return `ErrorCode::NotImplemented`, an empty optional or a default value.

```cpp
#pragma once

// Nearby devices (docs/nearby-devices-spec.md). Public boundary: pure functions, and PeerService.

#include "mpvx/queue.hpp"
#include "mpvx/watch_history.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx {
class LibraryService;
class Player;
class PlaylistStore;
class RangeReader;
}

namespace mpvx::peer {

inline constexpr int kProtocolVersion = 1;
inline constexpr std::string_view kServiceType = "_mpvx._tcp";
inline constexpr std::string_view kAlpn = "mpvx-peer/1";
inline constexpr std::string_view kUriScheme = "mpvxpeer";
inline constexpr std::uint16_t kDefaultPort = 47650;
inline constexpr std::size_t kMaxDeviceNameBytes = 63;
inline constexpr std::size_t kMaxPairedDevices = 16;
inline constexpr std::size_t kMaxJsonFrame = 1u << 20;
inline constexpr std::size_t kMaxJsonFrameUnpaired = 4u << 10;
inline constexpr std::size_t kMaxReadBytes = 1u << 20;
inline constexpr std::size_t kMaxHandoffQueue = 1000;
inline constexpr std::chrono::seconds kPairingTimeout{60};
inline constexpr std::chrono::seconds kPeerSilence{25};
inline constexpr std::chrono::seconds kMaxClockSkew{300};
inline constexpr std::chrono::hours kTombstoneRetention{24 * 90};

// On the wire as the snake_case name. NotImplemented is for stubs only and is never sent.
enum class ErrorCode : std::uint8_t {
    NotImplemented,
    ProtocolError,    // malformed or oversized frame, or a message this state doesn't allow
    UnknownMethod,
    BadParams,
    NotPaired,
    Busy,             // a pairing, handoff or stream limit is reached
    Cancelled,
    Expired,
    CommitMismatch,
    KeyMismatch,      // local only: the device that answered isn't the one that was dialled
    Unreachable,      // local only
    Offline,          // local only: the connection ended before the answer
    Stale,            // the video or the queue changed since the caller last saw it
    NotFound,
    NotInLibrary,
    Unsupported,      // the target can't open this kind of video
    PlaybackFailed,
    NotNow,           // Android: the app is hidden and may not start playback
    ClockSkew,
    Io,
};
struct PeerError {
    ErrorCode code{ErrorCode::NotImplemented};
    std::string message;  // for the user; never holds a path
    friend bool operator==(const PeerError&, const PeerError&) = default;
};
template <class T>
using Result = std::expected<T, PeerError>;

[[nodiscard]] std::string_view to_wire(ErrorCode code) noexcept;
[[nodiscard]] std::optional<ErrorCode> error_from_wire(std::string_view name) noexcept;

// --- Identity and pairing (§2, §3) ---------------------------------------------------------

using Fingerprint = std::array<std::byte, 32>;  // SHA-256 of the DER SubjectPublicKeyInfo
using Nonce = std::array<std::byte, 32>;

[[nodiscard]] std::string to_hex(std::span<const std::byte> bytes);
[[nodiscard]] std::optional<Fingerprint> parse_fingerprint(std::string_view hex) noexcept;
[[nodiscard]] Fingerprint pairing_commitment(const Fingerprint& responder, const Fingerprint& initiator, const Nonce& responder_nonce);
// Always six ASCII digits.
[[nodiscard]] std::string pairing_code(const Fingerprint& initiator, const Fingerprint& responder,
                                       const Nonce& initiator_nonce, const Nonce& responder_nonce);
// Trimmed, or nullopt if empty, too long, not UTF-8, or with control or bidi-control characters.
[[nodiscard]] std::optional<std::string> normalize_device_name(std::string_view name);

enum class PairingState : std::uint8_t { Idle, Exchanging, ShowingCode, LocalConfirmed, RemoteConfirmed, Paired, Failed };
enum class PairingEvent : std::uint8_t { Start, CodeReady, ConfirmLocal, ConfirmRemote, Cancel, CancelRemote, Timeout, Disconnected, BadPeer };
struct PairingStep {
    PairingState next{PairingState::Idle};
    std::optional<ErrorCode> error;  // set exactly when next == Failed
    friend bool operator==(const PairingStep&, const PairingStep&) = default;
};
[[nodiscard]] PairingStep pairing_step(PairingState state, PairingEvent event) noexcept;  // §2.4

struct NetAddress {
    std::array<std::byte, 16> bytes{};  // IPv4 as ::ffff:a.b.c.d
    std::uint32_t scope{0};             // interface index of a link-local address
    friend bool operator==(const NetAddress&, const NetAddress&) = default;
};
struct InterfaceAddress {
    NetAddress address;
    int prefix_length{128};  // for IPv4 as well: 96 + its own
    std::uint32_t index{0};
    bool up{false};
    bool loopback{false};
    bool point_to_point{false};
};
// Whether `peer` is on a network this device is directly attached to (§3.5).
[[nodiscard]] bool is_on_link(const NetAddress& peer, std::span<const InterfaceAddress> interfaces) noexcept;

// --- Framing (§3.4) ------------------------------------------------------------------------

enum class FrameType : std::uint8_t { Json = 1, Data = 2 };
struct Frame {
    FrameType type{FrameType::Json};
    std::string payload;
    friend bool operator==(const Frame&, const Frame&) = default;
};
[[nodiscard]] std::string encode_frame(const Frame& frame);
class FrameDecoder {
public:
    explicit FrameDecoder(std::size_t max_json_payload = kMaxJsonFrameUnpaired);
    void set_max_json_payload(std::size_t bytes) noexcept;
    // After an error, every further call returns the same error.
    [[nodiscard]] Result<std::vector<Frame>> feed(std::span<const std::byte> bytes);
private:
    std::size_t max_json_;
    std::string pending_;
    std::optional<PeerError> error_;
};

// --- Content and sync (§5) -----------------------------------------------------------------

using ContentId = std::string;  // 32 lowercase hex digits
[[nodiscard]] bool is_content_id(std::string_view s) noexcept;
// Io if a read fails or comes back short, BadParams for an empty file.
[[nodiscard]] Result<ContentId> compute_content_id(RangeReader& reader);

struct HistoryRecord {
    ContentId content;
    std::int64_t changed_at{0};  // unix seconds
    bool deleted{false};
    bool watched{false};
    double position_sec{0};
    double duration_sec{0};
    friend bool operator==(const HistoryRecord&, const HistoryRecord&) = default;
};
// The record both devices keep. Commutative, associative and idempotent.
[[nodiscard]] HistoryRecord merge_history(const HistoryRecord& a, const HistoryRecord& b) noexcept;
// The time of a new local change: later than what it replaces, even if the clock is behind.
[[nodiscard]] std::int64_t next_change_time(std::int64_t now_sec, std::optional<std::int64_t> replaced) noexcept;
[[nodiscard]] Result<HistoryRecord> parse_history_record(std::string_view json);

struct PlaylistItemRecord {
    std::string id;  // 32 hex digits
    ContentId content;
    std::string title;
    double duration_sec{0};
    std::int64_t added_at{0};    // unix ms
    std::int64_t removed_at{0};  // unix ms; the entry is in the playlist if added_at > removed_at
    std::string order;
    std::int64_t order_at{0};
    friend bool operator==(const PlaylistItemRecord&, const PlaylistItemRecord&) = default;
};
struct PlaylistRecord {
    std::string id;
    std::string name;
    std::int64_t created_at{0};
    std::int64_t renamed_at{0};
    std::int64_t changed_at{0};
    std::int64_t deleted_at{0};  // the playlist exists if changed_at > deleted_at
    std::vector<PlaylistItemRecord> items;  // sorted by id
    friend bool operator==(const PlaylistRecord&, const PlaylistRecord&) = default;
};
// Requires a.id == b.id; otherwise returns `a`. Commutative, associative and idempotent.
[[nodiscard]] PlaylistRecord merge_playlist(const PlaylistRecord& a, const PlaylistRecord& b);
// A key strictly between the two; "" stands for no neighbour. nullopt if lo >= hi, a key is
// invalid, or the result would exceed 64 characters (the playlist is then renumbered).
[[nodiscard]] std::optional<std::string> order_key_between(std::string_view lo, std::string_view hi);

// --- Service -------------------------------------------------------------------------------

enum class DeviceStatus : std::uint8_t { Offline, Available, Connecting, Connected, NeedsUpdate };
enum class Platform : std::uint8_t { Unknown, Linux, Android };
struct Device {
    Fingerprint fingerprint{};
    std::string name;
    Platform platform{Platform::Unknown};
    bool paired{false};
    DeviceStatus status{DeviceStatus::Offline};
    friend bool operator==(const Device&, const Device&) = default;
};
struct RemotePlayback {
    std::uint64_t load{0};  // 0 = nothing is open
    std::string title;
    double position_sec{0};
    double duration_sec{0};
    double speed{1};
    bool paused{true};
    bool buffering{false};
    double volume{100};
    double volume_max{100};
    bool muted{false};
    std::uint64_t queue_revision{0};
    std::size_t queue_index{0};
    std::size_t queue_size{0};
    friend bool operator==(const RemotePlayback&, const RemotePlayback&) = default;
};
struct RemoteQueueItem {
    std::string title;
    std::optional<ContentId> content;
    friend bool operator==(const RemoteQueueItem&, const RemoteQueueItem&) = default;
};
struct RemoteQueuePage {
    std::uint64_t revision{0};
    std::size_t offset{0};
    std::size_t total{0};
    std::vector<RemoteQueueItem> items;
};
struct PairingPrompt {
    Fingerprint fingerprint{};
    std::string name;
    std::string code;
    PairingState state{PairingState::Idle};
    std::optional<ErrorCode> error;
    bool name_already_paired{false};
};

// All of it is called, and calls back, on the GUI thread.
struct PeerCallbacks {
    std::function<void()> on_devices_changed;
    std::function<void(const PairingPrompt&)> on_pairing;
    std::function<void(const Fingerprint&, const RemotePlayback&)> on_playback;
};
using Done = std::function<void(Result<void>)>;

struct PeerOptions {
    std::filesystem::path state_dir;
    std::filesystem::path cache_dir;
    std::string device_name;
    Platform platform{Platform::Linux};
    std::uint16_t port{kDefaultPort};
    std::function<void(std::function<void()>)> post;  // to the GUI thread
    std::function<std::int64_t()> now_ms;             // unix ms; default: the system clock
    std::chrono::milliseconds time_unit{1000};        // tests shorten every timeout with it
    bool allow_loopback{false};                       // tests
};

class Discovery;  // Port: Avahi over D-Bus, NsdManager, or a fake

class PeerService {
public:
    PeerService(PeerOptions options, PeerCallbacks callbacks, std::unique_ptr<Discovery> discovery,
                std::shared_ptr<Player> player, std::shared_ptr<LibraryService> library, std::shared_ptr<PlaylistStore> playlists);
    ~PeerService();
    PeerService(const PeerService&) = delete;
    PeerService& operator=(const PeerService&) = delete;

    [[nodiscard]] Result<void> set_enabled(bool on);
    [[nodiscard]] bool enabled() const noexcept;
    [[nodiscard]] std::uint16_t port() const noexcept;  // 0 while off
    [[nodiscard]] Fingerprint fingerprint() const noexcept;
    [[nodiscard]] std::vector<Device> devices() const;

    [[nodiscard]] Result<void> start_pairing(const Fingerprint& device);
    void confirm_pairing();
    void cancel_pairing();
    [[nodiscard]] Result<void> forget(const Fingerprint& device);

    [[nodiscard]] std::optional<RemotePlayback> playback(const Fingerprint& device) const;
    void set_paused(const Fingerprint& device, bool paused, Done done);
    void seek_to(const Fingerprint& device, std::uint64_t load, double seconds, Done done);
    void set_volume(const Fingerprint& device, double volume, Done done);
    void set_muted(const Fingerprint& device, bool muted, Done done);
    void queue_page(const Fingerprint& device, std::size_t offset, std::size_t limit, std::function<void(Result<RemoteQueuePage>)> done);
    void queue_jump(const Fingerprint& device, std::uint64_t revision, std::size_t index, Done done);
    void queue_remove(const Fingerprint& device, std::uint64_t revision, std::size_t index, Done done);
    void queue_insert_next(const Fingerprint& device, ContentId video, Done done);
    void queue_append(const Fingerprint& device, ContentId video, Done done);

    void hand_over(const Fingerprint& device, Done done);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mpvx::peer
```

**Changes to existing interfaces**

| Where | Change |
| :--- | :--- |
| `WatchHistoryStore` | Removal by the user, pruning and eviction become distinguishable; `next_change_time()` is used for every change; an observer for changed keys |
| `PlaylistStore` | `removed`, `order` and `renamed_at` lines are understood; `apply(PlaylistRecord)`; `restore_entry()` renews `added_at` |
| `PlaybackQueue` | `revision()`, which grows with every change |
| `SchemeTable::builtin()` | The `mpvxpeer` rule |
| `Config` | `[devices]`, `Category::Devices`, `SettingsPage::Devices` |
| `stream_broke` in `app_run.cpp` | Asks `PeerService` too |

---

## 17. Test Plan Hints

**Fuzz targets** (as in `tests/fuzz/`): `FrameDecoder::feed` with random splits; `parse_history_record`; the JSON of every method; `peers.tsv`, `history-deleted.tsv` and `content-ids.tsv`; TXT records.

**Properties**
- `merge_history` and `merge_playlist`: commutative, associative, idempotent.
- Two or three simulated devices with random edits, clocks up to 300 s apart, lost connections and repeated pages: once connected for long enough, all have the same records for shared content.
- `order_key_between(lo, hi)`: strictly between; 10,000 insertions at one spot either work or return `nullopt`.
- Decoding an encoded frame gives the same frame, however the bytes are split.
- `pairing_step`: every state × event pair against the table in §2.4.

**Real or fake**

| Dependency | Use | Why |
| :--- | :--- | :--- |
| OpenSSL | Real, two `PeerService` objects over loopback | The TLS settings are what is being tested |
| Discovery | Fake port | CI has no multicast. One manual test with real Avahi. |
| Clock and times | `now_ms`, `time_unit` | 25 s and 60 s limits in milliseconds |
| Player | Real, `vo=null`, as in the plugin tests | The end-of-file behaviour (§6.4) can't be faked credibly |
| Peer that misbehaves | A raw TLS client in the test | Must send what `PeerService` never would |
| Android service, freezing | Reference phone | No substitute |

**Zero-value traps.** These pass against an empty stub unless a contrasting case stands beside them:
- "Nothing is saved after cancelling" → also: a completed pairing **is** saved, and survives a restart.
- "An unpaired device is refused" → also: the same call from a paired one works.
- "`is_on_link` is false for an outside address" → also: true for one inside.
- "Pruning isn't synced" → also: removing the same entry **is**.
- "The video isn't marked as watched when the desktop goes offline" → also: it is, at the real end of the same stream.
- "The first device doesn't pause on failure" → also: it does on success.
- `ErrorCode` starts with `NotImplemented`, so no expected error equals the default.

---

## 18. Open Questions

**Checks to run first.** They need the reference phone or the Android toolchain, and block only what is named.

| ID | Question | Who | Blocks |
| :--- | :--- | :--- | :--- |
| A1 | Does a `connectedDevice` service keep the phone streaming with the screen off, for a whole film? Is a Wi-Fi lock needed? | Maintainer, on the phone | §7.4 on Android |
| A2 | Does an open connection survive while only `PlaybackService` runs? | Maintainer, on the phone | §4.5 on Android |
| A3 | Do glaze 9.1.0 and OpenSSL 3.5 build with clang-p2996 and NDK r30? | Developer | All Android work |
| A4 | Does Avahi's browsing work from the toolbox and from packaged builds for a whole session? | Developer | Phase 1 release, not its tests |

**[H-39] Product decisions: closed by the owner, 2026-12-31.** None is open.

| ID | Question | Decision **(owner)** | Where |
| :--- | :--- | :--- | :--- |
| Q1 | Should the phone stream handed-over videos to the desktop? (§6 and §7 of the draft disagree.) | **Yes**, only those | §7.4 |
| Q2 | Should external subtitles next to a video be served? | **No** | §6.2 |
| Q3 | Does clearing the history on one device clear it on the others? | **Yes**, and the dialog says so | §5.5 |
| Q4 | Should playlists show entries that the other device doesn't have? | **Not for now**, only their number. Can be revisited after v1; unmatched entries would then have to be stored. | §5.8 |
| Q5 | Is all-or-nothing trust per device enough? | **Yes** | §3.3 |

---

## 19. Hand-Off Gate

| Condition | Portable core and Linux | Android runtime |
| :--- | :--- | :--- |
| No unverified claim that tests depend on | ✅ | ❌ A1–A3 |
| Every sunset date has a mitigation | ✅ §14 | ✅ §9.1, §14 |
| Every edge case has a concrete result | ✅ | ✅ |
| Every state × event is defined | ✅ §2.4, §7.2 | ✅ |
| Stubs exist and compile | ✅ GCC 16.2.1 | ❌ not tried with clang-p2996 (A3) |

**Result:** ready for test writing for the portable core and Linux. **Not ready** for Android until A1–A3 are answered.
