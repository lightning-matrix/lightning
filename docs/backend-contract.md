# Backend contract

`src/matrix/MatrixClient.h` is the swap seam. UI, models, `AppController`
and everything above them depend only on this interface — never on a
concrete backend. This document describes exactly what a concrete
backend must do to slot in cleanly.

## Rules for any `MatrixClient` implementation

1. **Never block.** Every method returns immediately; work happens on
   internal queues / threads / QNetworkAccessManager callbacks, results
   arrive via signals.
2. **Signal-first state.** `AppController` reacts to `loginSucceeded`,
   `loggedOut`, `connectionStateChanged`, `roomsChanged`, `roomUpdated`,
   `timelineReset`, `eventAppended`, `eventReplaced`, `eventEdited`,
   `eventRedacted`, `reactionsChanged`, `eventsPrepended`,
   `paginationStateChanged`, `typingChanged`, `membersChanged`,
   `errorOccurred`. Do not rely on method return values to communicate
   state changes to the UI.
3. **Ordering.** Emit `loginSucceeded(userId)` before touching the room
   set. `AppController::onLoginSucceeded` calls `startSync()` — do not
   auto-start sync inside `login()`.
4. **Do not lie about E2EE.** If your backend does not decrypt
   `m.room.encrypted`, report the event as a placeholder (see how
   `CppHttpMatrixClient` renders them) and reject sends into encrypted
   rooms with `errorOccurred`. `CryptoManager::supportsE2ee` is the
   single source of truth for the UI badge — do not attempt to override
   it from a backend.
5. **Session lifecycle.** `restoreSession()` may return true (a session
   was restored, expect a `/whoami`-like verification later) or false.
   `detachSession()` ends only the local session for an account switch:
   no server sign-out, no store or token deletion, and `loggedOut()` is
   emitted for model cleanup. It returns false while a sign-out is in
   flight. `supportsLiveAdoption()`/`adoptLiveSession()` are the optional
   warm path described under "Account switching, live accounts and store
   ownership". `logout()` must eventually emit `loggedOut` even if the
   network call fails.
6. **Media URLs.** `mediaDownloadUrl` / `mediaThumbnailUrl` return
   `QUrl`s the UI can hand to `QImage` / `QDesktopServices`. If the
   backend has no media pipeline yet, return `QUrl()` — the UI already
   handles that.

## Send / edit / redact / react

All are fire-and-forget. On success:

- `sendTextMessage` / `sendReply` / `sendImage` / `sendFile`:
  emit `eventAppended` with a local echo (`eventId = "local:<txn>"`,
  `status = Sending`) *immediately*. When the server confirms, emit
  `eventReplaced` with the real `event_id` OR `eventStatusChanged`
  flipping the row to `Sent`. Never leave a "Sending…" row behind.
- `editMessage`: emit `eventEdited` after the server acks.
- `redactEvent`: emit `eventRedacted` after the server acks.
- `toggleReaction`: emit `reactionsChanged`.

### Acknowledged operations

`sendRoomTextAcked`, `sendThreadTextAcked`, `sendRoomContent` and
`createPoll` return an op id:

- `0` is a synchronous refusal; nothing is pending and no signal follows.
- Otherwise exactly one `roomSendFinished(opId, …)` answers it. `ok` means
  the room's send queue holds it (text, poll: local echo, SDK retry) or the
  server accepted it (`sendRoomContent`), never that a recipient has it. An unconfirmed failure may have been sent:
  `pending` for every op (other text and poll failures were aborted unsent),
  plus `network`, `rate_limited` and `unknown` for `sendRoomContent`. Never
  resend one except under the same `transactionId`.
- `sendsAbandoned` ends every op of that backend handle unanswered; callers
  settle them as failed or unconfirmed.
- Callers ignore ids they do not own and a second answer for a settled id. An
  op belongs to the client that issued it, not to the room on screen: a room
  switch keeps waiting for it; a client swap or sign-out settles it as failed.

## Thread replies (v0.4.1 / v0.4.4)

`MatrixClient::sendThreadReply` is a *non-pure* virtual:

```cpp
virtual void sendThreadReply(const QString &roomId,
                             const QString &threadRootEventId,
                             const QString &body)
{
    sendReply(roomId, threadRootEventId, body);
}
```

- **Mock** overrides to preserve `TimelineEvent::threadRootId` so
  `ThreadManager` and QML can see the thread grouping.
- **HTTP (v0.4.4)** overrides with a real `m.thread` relation:
  ```json
  { "m.relates_to": {
      "rel_type": "m.thread",
      "event_id": "$root",
      "is_falling_back": true,
      "m.in_reply_to": { "event_id": "$latest-or-root" }
  } }
  ```
  Local echo carries `threadRootId` (not `replyToEventId`) so QML
  renders the "in thread" chip immediately. The interface's txnId
  dedup + `eventReplaced` path handles the /sync round-trip
  unchanged. `processTimelineEvent` and the `/messages` pagination
  path both set `TimelineEvent::threadRootId` from
  `rel_type == "m.thread"`; when a thread event also carries a
  fallback `m.in_reply_to`, `replyToEventId` is cleared to avoid
  double-decoration in QML.
- **Rust** currently refuses with `errorOccurred` — same as every other
  send.

If you add server-side thread aggregation (unsigned["m.relations"]
["m.thread"] latest_event / count), do it inside
`CppHttpMatrixClient::processTimelineEvent` — no interface change
needed. Do not touch `sendReply` for thread work.

## Signal cheat sheet

| Signal | When to emit |
|---|---|
| `loginSucceeded(userId)` | After a POST /login (or /whoami restore) returns success. |
| `loginFailed(reason)` | Reasons should be user-facing strings; the UI shows them verbatim in Settings + Login. |
| `loggedOut()` | Fires exactly once per session teardown. |
| `connectionStateChanged(state)` | `Disconnected`, `Connecting`, `Syncing`, `Error`. |
| `roomsChanged()` | Full room set or ordering may have changed. |
| `roomUpdated(roomId)` | Single-room summary update (name, last preview, unread, encrypted flag, isSpace, childRoomIds). |
| `timelineReset(roomId)` | Room's timeline was replaced (e.g. on sync-since re-run). |
| `eventAppended(roomId, event)` | New event at the end of a room's timeline. Includes local echoes. |
| `eventReplaced(roomId, oldEventId, newEvent)` | Local echo (`local:<txn>`) resolved to a real event id. |
| `eventStatusChanged(roomId, eventId, status)` | `Sending` → `Sent` or `Failed` for local echoes when server response is empty. |
| `eventEdited(roomId, eventId)` | Body of that event has been replaced (`m.replace`). |
| `eventRedacted(roomId, eventId)` | Event was redacted. Timeline should render `[message deleted]`. |
| `reactionsChanged(roomId, eventId)` | Reactions bucket for a target event changed. |
| `eventsPrepended(roomId, events)` | Backfill pagination result. |
| `paginationStateChanged(roomId)` | `canPaginate` / `paginating` might have changed. |
| `typingChanged(roomId)` | `typingUsersFor(roomId)` returns different data now. |
| `membersChanged(roomId)` | `displayNameFor` / `avatarMxcFor` might return different data now. |
| `errorOccurred(message)` | User-facing error. AppController relays to `errorReported` and QML surfaces it in the status bar. |

## Spaces contract (v0.4.1 / v0.4.2)

`RoomInfo` carries Space membership:

- `isSpace == true` for a `m.room.create` with `type: m.space`. Space
  rooms are visible via `MatrixClient::rooms()` but the QML room list
  filters them out — they render as chips in `RoomListPane`.
- `childRoomIds` on a Space lists the room ids it contains (from
  `m.space.child` state events).
- `spaceId` on a normal room is a *primary parent* hint — Matrix
  actually allows a room in multiple Spaces, but the app treats
  `spaceId` as informational only. `SpaceManager` computes membership
  strictly from `childRoomIds`.

Concrete backends must populate `isSpace` and `childRoomIds` from
whatever sync data they see:

- **Mock (v0.4.1)** hardcodes one Space (`Team`) containing `General`
  and `Developers`; `dm-bob` stays outside.
- **HTTP (v0.4.2)** parses `m.room.create` (`content.type == "m.space"`)
  and `m.space.child` (state_key = child room id, `via[]` non-empty =
  active edge, empty = removed) inside
  `CppHttpMatrixClient::processStateEvent`. Both events are picked up
  from `rooms.join[roomId].state.events` **and** from timeline state
  events — Matrix delivers them in either bucket.
- **Rust** does not yet talk to a server.

If a backend adds or removes a Space edge later, emit
`roomUpdated(roomId)` on the Space room; `SpaceManager` rebuilds and
QML picks up the change automatically.

Robustness: `SpaceManager::rebuild` skips child room ids that are not
present in `MatrixClient::rooms()`. Backends do not need to filter
out unjoined children before returning them.

Cache persistence (v0.4.5): `CacheStore` persists both
`RoomInfo::isSpace` and `RoomInfo::childRoomIds` (comma-joined,
Matrix room ids never contain commas) as well as
`TimelineEvent::threadRootId`. Backends should populate these on
their `RoomInfo` / `TimelineEvent` instances and call the usual
`saveRoom` / `updateEvent` cache helpers; the schema migrates in
place via `ALTER TABLE ADD COLUMN` for pre-v0.4.5 databases.

## Rust SDK backend (v0.5.0-prep foundation)

`RustSdkMatrixClient` is compiled iff `ENABLE_RUST_SDK_BACKEND=ON`.
It is the C++ `QObject` backend wrapper; QML never calls Rust. Rust
owns the Matrix SDK client, async work, SDK SQLite store, and a JSON
event queue drained by C++ on a short `QTimer`.

Current Rust backend scope:

- password login through matrix-sdk;
- session restore from `SettingsManager`/`SecretStore` access token;
- joined-room sync;
- room-list events;
- basic text/notice/emote timeline events;
- plain text sends into unencrypted rooms.

Current Rust backend non-scope:

- no E2EE support claim yet;
- interactive encrypted sends are blocked; only the smoke-only
  encrypted-send probe is wired;
- pagination, replies, edits, redactions, reactions, media, typing,
  read receipts, Space child hierarchy, key backup, and verification
  are not wired through Rust yet.

These rules must hold:

1. **Crypto store isolation.** The SDK owns its own SQLite store at
   `${XDG_DATA_HOME}/MatrixClient/matrix-client/<safeUserId>/matrix-rust-sdk-store/`.
   That directory is per-account and disjoint from the C++
   `CacheStore` (`cache.sqlite`). Access tokens are still owned by
   `SecretStore`, never by either SQLite file. `--reset-crypto-store`
   removes only the Rust SDK directory; it never touches
   `cache.sqlite` or the SecretStore.
2. **Thread model.** The Rust side spins up a Tokio runtime on its
   own thread. C++ never blocks on Rust. Prefer a queue-and-poll
   pattern: Rust enqueues serialised event JSON, C++ drains via a
   short `QTimer` on the main thread. No cross-thread callbacks.
3. **Panic isolation.** FFI entry points should convert recoverable
   failures into error strings or queued error events. Do not rely on
   C++ to recover from Rust panics.
4. **Encrypted send remains blocked until verified.** The composer may
   allow encrypted sends only after the Rust backend has real encrypted
   read/send and `CryptoManager::supportsE2ee()` returns true.
5. **Historical undecryptable messages still render placeholders.**
   Cross-signing, key backup, and secret storage are NOT scope for
   the initial matrix-sdk landing. Messages from before the
   current device joined a room may never decrypt on this device
   until key backup lands. QML shows `[unable to decrypt]` for
   those, distinct from the current
   `[encrypted message - E2EE not implemented yet]`.
6. **`CryptoManager::supportsE2ee` gate.** The compile-time gate
   `RUST_SDK_E2EE_WIRED` is defined only by the CMake path that
   has verified encrypted read/send. When both
   `ENABLE_RUST_SDK_BACKEND` and `RUST_SDK_E2EE_WIRED` are defined
   AND the active backend is `rust`, `supportsE2ee` returns true. Any
   other combination returns false. Do not add a runtime override that
   flips this to true without recompiling.
7. **Encrypted timeline cache policy.** C++ `CacheStore` must not
   persist encrypted `TimelineEvent` rows yet. If the Rust SDK emits a
   decrypted encrypted-room body, it may be displayed in memory, but
   `CacheStore::appendEvent`, `updateEvent`, and `replaceEventId`
   skip/delete that row so `cache.sqlite` does not contain decrypted
   encrypted-room plaintext.
8. **Persistent smoke session sidecar.** The headless smoke harness may
   opt into persistent SDK state with `LIGHTNING_TEST_PERSISTENT_STORE=1`.
   That mode uses the normal account SDK store and a smoke-only
   MatrixSession sidecar
   `${XDG_DATA_HOME}/MatrixClient/matrix-client/<safeUserId>/matrix-rust-sdk-smoke-session.json`.
   The sidecar contains an access token, is never printed, and must not
   be routed through or overwrite the interactive QSettings/SecretStore
   session.

### Rust → C++ FFI event schema (v0.5.0-prep+3)

The C++ side drains one JSON-per-line event per
`mx_rust_poll_event(handle)` call. Empty string means the queue is
empty. All events are objects with a `"type"` discriminator. The
operation-outcome events are documented in
[Operation outcome guarantee](#operation-outcome-guarantee-rust-backend)
below; any other unrecognized type falls through `handleRustEvent`
with no action.

- `{"type":"status","state":"connecting"|"syncing"|"disconnected"|"error"}`
  — direct `ConnectionState` change. C++ mirrors into
  `setState(...)` without side-effects.
- `{"type":"login_ok","homeserver":"...","user_id":"@x:h","device_id":"...","access_token":"..."}`
  — **sensitive.** The `access_token` field must be routed only to
  `SettingsManager::saveSession` (SecretStore-backed) and never
  logged. C++ then emits `MatrixClient::loginSucceeded(user_id)`.
- `{"type":"login_failed","message":"..."}` — human-facing string;
  never contains a token.
- `{"type":"logged_out"}` — Rust confirmed the logout; C++ clears
  its own state and emits `loggedOut()`.
- `{"type":"rooms","rooms":[{...}, ...]}` — full joined-room
  snapshot. Each entry: `id`, `name`, `topic`, `avatar_url`,
  `last_message_preview`, `last_activity_ms`, `unread_count`,
  `encrypted`, `is_space`, `prev_batch`, `child_room_ids`.
- `{"type":"initial_sync_done"}` — first sync response processed;
  C++ flips `initialSyncDone` to true.
- `{"type":"timeline_event","room_id":"!r","event":{...}}` — one
  timeline row. `event` fields: `event_id`, `sender`, `body`,
  `msgtype` ("text" | "notice" | "emote" | "encrypted"),
  `timestamp_ms`, `is_encrypted`, `is_decrypted`, `undecryptable`,
  and optional `error_kind`. The legacy `decrypted` bool is still
  emitted for one release for backward compatibility. On encrypted
  rows the SDK failed to decrypt, C++ renders `[unable to decrypt yet]`
  regardless of body. **Ciphertext is never sent through the FFI.**
- `{"type":"send_ok","room_id":"!r","transaction_id":"...","event_id":"$..."}`
  — server accepted our text send; C++ upgrades the local echo.
- `{"type":"send_failed","room_id":"!r","transaction_id":"...","message":"..."}`
  — send failed; C++ flips the local echo to `Failed`.
- `{"type":"sync_error","message":"..."}` — sync loop errored;
  C++ emits `errorOccurred`.
- `{"type":"error","message":"..."}` — miscellaneous error from a
  Rust helper task or FFI validation. C++ emits `errorOccurred`.
- `{"type":"op_outcome","op_id":17,"lifecycle":4,"family":"room_widgets","outcome":"failed","category":"network"}`
  — generic exceptional terminal for a correlated operation (see
  [Operation outcome guarantee](#operation-outcome-guarantee-rust-backend)).
  `family`, `outcome` and `category` are allow-listed labels; there is
  never a generic success event, because a typed family result is the
  success payload. No raw SDK error text, URL, path, request content,
  token or key appears in this envelope.
- `{"type":"queue_overflow","message":"..."}` — the Rust *session*
  event lane reached its `EVENT_QUEUE_CAP = 4096` bound and dropped
  the oldest session events. C++ logs `qCWarning(lcRust)`, raises a
  non-fatal `errorOccurred`, resyncs rooms and reopens the open room
  under a bounded recovery-reopen budget. Almost certainly a stalled
  C++ poll timer (UI thread blocked); investigate that. This notice
  settles **no** operation: it is not completion evidence for any
  command, and the command lane's reserved terminals never depend on
  it (see the guarantee below).

**FFI ownership.** Every `char*` returned by an `mx_rust_*`
function is heap-allocated by Rust (`CString::into_raw`). C++ must
release it exclusively via `mx_rust_free_cstring`. Never call
`free()` on it. `takeRustString` in `RustSdkMatrixClient.cpp` is
the sanctioned wrapper.

**Smoke-only session FFI.**

- `mx_rust_set_session_file(handle, path)` configures the optional
  persistent smoke MatrixSession sidecar. Passing an empty path clears
  it. The path itself is not secret; file contents are.
- `mx_rust_restore_from_file(handle, homeserver, expected_user_id)`
  reads the configured sidecar, verifies homeserver and account, and
  restores the Matrix SDK session without passing an access token back
  through C++. Results still arrive as `login_ok` / `login_failed`
  events. `login_ok` from this path carries user/device/homeserver but
  no access token.

These calls are reserved for `--rust-sdk-smoke-test`. Interactive
restore continues to use `SettingsManager`/`SecretStore`.

**Panic isolation.** Every `#[no_mangle]` entry point in
`rust/src/lib.rs` wraps its body in
`catch_unwind(AssertUnwindSafe(...))`. Panics become
`"error: Rust SDK FFI panic was caught."` strings for string-
returning functions, or silent no-ops for void-returning ones.
The Qt process cannot be aborted by Rust code.

## Operation outcome guarantee (Rust backend)

This section states what a consumer author may rely on for correlated
Rust operations on the current tree. Per-function routes, families and
the rows that carry **no** such guarantee are in
`docs/ffi-operation-inventory.md`. Note `ffi-wrapper-contract` checks
only that inventory's machine-readable rows, totals and ignored-return
list (`tests/FfiWrapperContractTest.cpp`); it does not check this
section's scope split — that split is audited prose, and the
inventory's evidence table is where row-by-row mechanism assignments
live. Every claim below names its executable evidence; there is no
guarantee beyond them.

### ABI boundary (unchanged)

No exported signature was changed by the outcome work: the header in
`rust/include/matrix_rust.h` still returns `""` for an accepted async
start and `"error: …"` for a synchronous refusal, and every returned
`char*` is still released only via `mx_rust_free_cstring`. Correlation
uses the `op_id` / `flow_id` / `transaction_id` each function already
carried; rows whose legacy signature has no usable identity remain
listed as `blocking-follow-up` in the inventory instead of being
silently re-signed.

### Scope

The guarantee is split by mechanism, audited row by row against the
Qt wrappers in `src/matrix/RustSdkMatrixClient.cpp` (the inventory's
evidence table assigns each covered example to one group):

- **(a) Dual-ledger rows** — Rust guard *and* Qt `begin`/`accept`:
  the wrapper calls `OperationLedger::begin` before invoking Rust
  and `accept` on `""`, and Rust spawns through
  `spawn_correlated_action` / `spawn_correlated_media_fetch` /
  `admit_correlated_read` into `opoutcome::Ledger`
  (`rust/src/opoutcome.rs`) with a reserved delivery-lane slot.
  Most `identity`, `rooms`, `room_widgets`, `search` and `calls`
  rows are in this group, as are the space-child wrappers for
  add/order/suggested/remove only (`mx_rust_space_children` itself
  rides a plain `spawn_room_action` in `discover.rs` and is
  uncovered). Named exceptions that look dual-ledger from the Qt
  side but are group (c) by mechanism: `mx_rust_cross_signing_action`,
  `mx_rust_set_display_name`, `mx_rust_set_own_avatar`/
  `clear_own_avatar` and `mx_rust_room_widget_write` (see group c).
  These rows get the admission, single-settle and panic-settle
  claims below. The bounded-delivery claim (reservation becomes a
  protected undelivered final) is narrower: it covers generic
  envelopes and typed terminals routed through
  `enqueue_terminal_routed` on the command lane, **not** typed
  terminals a worker `enqueue`s on the session lane — several
  group-(a) rows do the latter (`device_renamed`/
  `backup_action_result`, `rust/src/lib.rs:5890,5983`;
  `call_send_result`, `rust/src/calls.rs:290`; `rtc_session`,
  `rust/src/rtc.rs:1433`), and those records remain evictable on
  session-lane overflow even though their admission and
  panic-settle (a generic envelope on the command lane) apply.
  See [Bounded delivery](#bounded-delivery). The logical key is
  `(bridge, lifecycle, op_id)`; ids are never reused within a bridge
  lifetime, and a new bridge starts fresh
  (`setBridge`/`retireBridge`).
- **(b) Rust-guard-only rows** — the Rust side reserves and settles,
  but the Qt wrapper never calls `m_operations.begin`: `media`
  (`mx_rust_media_fetch`, `mx_rust_media_fetch_mxc`,
  `mx_rust_media_cache_clear`), `link_media`, `gifs` and
  `settings_sync` (push-rule) rows, the `identity` ignore rows
  (`mx_rust_set_user_ignored`, `mx_rust_list_ignored_users`), plus
  individual `rooms` rows whose wrappers skip the ledger
  (`set_room_name`/`topic`/`avatar`, `set_member_power_level`,
  `set_room_power_level_key`, `moderate_user`, `get_url_preview`,
  `report_message`, `event_cache_clear`, …). For these there is **no Qt settle and no
  duplicate tombstone**: a typed terminal is delivered as-is
  (the dual-owned room-edit/space-child branch explicitly accepts
  an `Unknown` Qt verdict), a duplicate typed terminal is not
  suppressed by the Qt ledger, and a generic panic envelope
  produces **no Qt signal** — `handleGenericOperationOutcome`
  settles it `Unknown`/non-`Won`, logs `rejected operation outcome`
  and returns (`RustSdkMatrixClient.cpp:6199`) — and the consumer
  sees nothing. The Rust reservation, panic-settle and
  512-slot claims below apply to group (b) with the same
  command-lane/session-lane split as group (a); the Qt normalization
  claims do not.
- **(c) Qt-only rows** — `auth` and `export` families
  (`mx_rust_oauth_management_url`, `mx_rust_change_password`,
  `mx_rust_password_change_probe`, `mx_rust_export_room_keys`), plus
  the `identity`/`room_widgets` exceptions `mx_rust_cross_signing_action`,
  `mx_rust_set_display_name`, `mx_rust_set_own_avatar`/`clear_own_avatar`
  and `mx_rust_room_widget_write`:
  the Qt wrapper begins/accepts and the Qt ledger is the
  single-settle mechanism, but Rust has **no ledger guard and no
  reserved slot**. Workers run on plain `spawn_room_action` whose
  spawn result is discarded, and enqueue typed terminals on the
  *session* lane (`enqueue`, `rust/src/lib.rs:16379`): those
  records are unreserved and evictable when the session lane
  overflows, and a worker panic produces **no terminal at all** —
  the Qt entry stays pending until lifecycle retirement. No
  admission-budget, panic-settle or bounded-delivery claim applies
  to group (c); only the Qt-side single-settle/tombstone behaviour
  does. The named exceptions ride plain spawns too
  (`spawn_room_action` in `rust/src/profile.rs:59,321,364` and
  `rust/src/widgets.rs:70`; cross-signing uses
  `spawn_reported_action` in `rust/src/uia.rs:1050`, whose panic
  yields only an uncorrelated `error` event) — same absence of Rust
  guard, reserved slot and panic-settle. One further exception: `exportRoomKeys` returns its op id
  even on a synchronous Rust refusal and queues one
  `roomKeyExportFinished(opId, false, 0, category)` signal after
  returning (`RustSdkMatrixClient.cpp:11608`) — for this wrapper
  `0` does **not** mean refused, unlike every other covered wrapper.

`mx_rust_room_bridges` (Rust `Family::Rooms`), `mx_rust_local_search`,
`mx_rust_media_history_page`, `mx_rust_event_at_timestamp`
(correlated spawn, `rust/src/rooms.rs:4668`) and
`mx_rust_request_event_source` (correlated spawn,
`rust/src/rooms.rs:4762`) are **not** covered examples of any
group: their wrappers ignore the FFI return string
(`IGNORED (legacy contract: …)` in the inventory; the last two
discard it and always return the op id,
`src/matrix/RustSdkMatrixClient.cpp:9989`), so a refused start is
invisible to the caller — no admission guarantee. Their Rust
workers do reserve/settle internally, but consumers must treat
silence as *no answer*, exactly like group (b)'s generic envelope.

Everything else keeps its older, weaker route and must not be read as
covered: lifecycle/auth flows scoped by account lifecycle (inventory
`lifecycle` rows), generation-scoped subscriptions (`subscription`
rows), SDK-owned sends correlated by transaction/timeline identity
(`sdk-send` rows, which never enter a bridge queue), synchronous
`sync`/`control` rows, the legacy ignored-return sites listed in the
inventory, and the 39 `blocking-follow-up` rows (all without an
operation identity). A `queue_overflow` notice, an
uncorrelated `error` event, or a typed event for an operation this
bridge never admitted completes nothing except where a row
explicitly tolerates untracked legacy callers (`room_members`,
`room_member_check`, `room_own_permissions`, `rtc_send_result`, and
the dual-owned room-edit/space-child families).

### Admission and refusal

Groups (a) and (c) — wrappers that call `OperationLedger::begin`:

1. The Qt wrapper allocates the op id and calls `begin` (tentative)
   before invoking Rust. A `begin` refusal (invalid id, busy,
   duplicate, retired lifecycle) returns without calling Rust.
2. Group (a) additionally: Rust validates arguments and reserves
   **both** the delivery lane slot and the ledger record before any
   side effect (`reserve_terminal`, then `Ledger::admit`). A full
   budget, a duplicate id, a retired lifecycle or a poisoned ledger
   refuses admission closed — it never returns
   accepted-without-tracking. Group (c) has no such budget on the
   Rust side; its only admission gate is the Qt `begin`.
3. Refusal is the synchronous `"error: …"` string. The wrapper calls
   `refuse`, which tombstones the id so a late terminal is dropped
   as a duplicate, and either returns `0` (callers that allocate the
   id never enter a pending state) or, for caller-supplied ids,
   queues exactly one family failure signal after the call returns
   (`synchronousRefusalIsQueuedAfterReturnAndLateTerminalIsDropped`).
   Rust emits no terminal for a refused start; `0` is never an
   accepted operation. Sole exception: `exportRoomKeys` (group c)
   returns the op id on refusal and queues its typed failure
   signal (see Scope).
4. `""` means accepted: the wrapper calls `accept` and the id becomes
   the pending key. A terminal arriving while still tentative
   (before the synchronous call returned) is rejected, not settled.

Group (b) — wrappers that never call `begin`: there is no tentative
state and no Qt tombstone. Refusal is still the synchronous
`"error: …"` string and the wrapper returns `0` (or drops the
call), but nothing on the Qt side records the id, so the
duplicate-suppression and queued-refusal-signal claims above do not
apply; only the Rust-side reservation refusal (busy string from the
correlated spawn) is visible, as a returned error/0.

### Normalized completion

On the correlated-spawn path (groups a and b) one completion guard
owns the single terminal transition per operation:

- a typed family result settles the Rust ledger and releases the
  reservation with **no** generic event (`finish_typed`), or
- an exceptional finish (`failed` with an allow-listed category,
  `cancelled`, `panicked`) emits one `op_outcome` envelope through
  the same guard — never both, never twice. A dropped guard (task
  never spawned) settles as `panicked`; a panicking worker settles
  as `panicked` with the panic payload kept out of the envelope.

Those are Rust-side claims. Whether a consumer sees exactly one
completion additionally depends on the group: in group (a) the Qt
ledger settles the key once (below); in group (b) there is no Qt
settle, so a typed terminal is delivered as-is and a generic
envelope yields no signal at all; in group (c) the Qt ledger
settles once but a Rust panic yields no terminal to settle.

Where the Qt ledger is engaged (groups a and c) it settles each key
once: duplicate typed/generic events, repeated finishes,
foreign-family envelopes and stale generations are discarded and
counted in bounded diagnostics (`duplicate`, `stale`,
`foreignFamily`, `unknown`). Partial member snapshots
(`room_members` with `partial=true`) are progress, not a terminal.

Generic dispatch currently exists only for the `identity`,
`room_widgets`, `search`, `rooms` and `calls` families
(`dispatchGenericOperationTerminal`). For any other family a generic
envelope settles the Rust and Qt ledgers but emits no family signal
and is logged; those consumers rely on their typed terminal alone and
must treat a silent generic settle as *no answer*, not as failure.

### Indeterminate (deadline observation, not a terminal)

Both ledgers carry an `Indeterminate` state that holds the slot and
still accepts the late matching terminal, settling it once
(`lateSuccessAfterIndeterminateSettlesOnce`). No production caller
marks an operation indeterminate today: there is no consumer deadline
timer wired to `markIndeterminate`, and no 30-second read deadline is
enforced by the bridge. An operation that never answers therefore
stays `Pending` — visibly unsettled and still holding its slot —
until lifecycle retirement, and consumers must not invent a timeout
failure for it. `indeterminate` is never a backend terminal outcome
(the only terminals are `succeeded`, `failed`, `cancelled`,
`panicked`) and never licenses a retry.

### Cancellation races

Cancellation is a request, never proof of effect. The ledger's
`CancelRequested` state exists and is tested
(`state_transition_table_matches_the_contract`), but no production
entry point calls `request_cancel`; the actual cancel routes are the
ones in the inventory's cancellation table, and their limits bind:

- abortable downloads (`mx_rust_media_cancel`, link media): the
  Rust side aborts the worker, drops the parked result, settles its
  ledger record `cancelled` and **discards it internally**
  (`take_terminal`, `rust/src/lib.rs:10972`) and releases the
  reserved slot — no `op_outcome` envelope and no `mediaFailed`
  reaches Qt (`cancelling_an_admitted_media_fetch_settles_its_slot`
  asserts the drained lane is empty). The caller settles locally:
  e.g. `MediaBridge::abortFetch`/`cancelSave` tears the fetch down
  without waiting for a terminal. Only a typed result that already
  won the settle race before the cancel is delivered, as its real
  outcome;
- room export cancel aborts the worker with no terminal event — the
  caller settles locally;
- timeline-send cancel is SDK-owned (`cancel_*` category or echo
  removal), not a bridge terminal;
- a sent or possibly-sent mutation is never reported `cancelled`
  merely because cancel was clicked.

Within the Rust ledger of a correlated-spawn operation, whoever
settles first wins (`simultaneous_completion_race_has_exactly_one_winner`);
there is no second, cancelling completion afterwards. Group (c)
rows have no such race to win: nothing settles on their Rust side.

### Bounded delivery

This section applies only to correlated-spawn families (groups a
and b). The command lane invariant is
`pending reservations + undelivered terminals <= COMMAND_QUEUE_CAP (512)`.
Admission beyond the budget refuses the start synchronously with the
busy path above, before anything mutates; a timeout or an
indeterminate observation never frees the slot.

What the reservation protects depends on the lane the terminal
actually travels, audited per enqueue site:

- **Protected (undelivered-final) path.** Generic exceptional
  envelopes (`report_terminal`) and typed terminals routed through
  `enqueue_terminal_routed` on the command lane (e.g.
  `user_search_result`, `rust/src/rooms.rs:178`;
  `event_cache_cleared`, `rust/src/aboutinfo.rs:448`) convert the
  reservation into one undelivered final record
  (`route_final`); polling that record releases the slot
  (`release_consumed_terminal`), and a second final for the same op
  is dropped as a duplicate.
- **Session-lane typed terminals.** Many group-(a)/(b) workers
  `enqueue` their typed result on the *session* lane instead
  (`device_renamed`/`backup_action_result`,
  `rust/src/lib.rs:5890,5983`; `call_send_result`,
  `rust/src/calls.rs:290`; `rtc_session`, `rust/src/rtc.rs:1433`).
  Admission and panic-settle still apply (a panic produces a
  generic envelope on the protected path), but on normal completion
  the spawn wrapper calls `finish_typed` +
  `release_reserved_terminal` (`rust/src/opoutcome.rs:752`), which
  releases the reservation immediately — the typed record itself
  sits unreserved in the 4096-entry session lane
  (`enqueue`, `rust/src/lib.rs:16379`) and **remains evictable on
  session-lane overflow**. The resulting `queue_overflow` notice
  settles nothing and fabricates no outcome for the evicted op.

Progress is
coalesced in separate bounded storage (`PROGRESS_CAP = 64` tracked
ops) and can never evict a reserved final; legacy and progress floods
evict only unreserved entries. Bulk payloads stay in their existing
owners and are dropped when their terminal is consumed, evicted or
the lifecycle retires. This is an in-process guarantee while the
bridge lives, not durable exactly-once delivery: a process crash
leaves a mutation's outcome unknown, and reconciliation on restart
goes through the SDK-owned job or server state — never by replaying
a request or persisting plaintext copies of it.

Group (c) (`auth`/`export` plus the `identity`/`room_widgets`
exceptions named in Scope) is outside this invariant: its typed
terminals ride the session lane (`enqueue`, cap 4096) with no
reservation, so a session-lane overflow can evict an undelivered
terminal and a panic produces none. Group (c) consumers get their
boundedness only from the Qt ledger's 512-entry pending cap at
`begin` time, not from delivery reservation.

### Lifecycle retirement

Retirement is local detachment, not a fabricated outcome. On logout,
sign-out, backend-handle replacement and generation advance the Qt
bridge calls `retireOperationLifecycle`, which drops every pending
record for that generation, clears its tombstones (the same id is
fresh in the next generation), and refuses that generation for the
rest of the bridge; later terminals for it are dropped as stale
(`retirementDropsPendingOwnershipAndRejectsLaterTerminals`). Events
also pass the pre-existing generation gate in `handleRustEvent`, so
a stale callback never reaches a model. The Rust ledger implements
the matching `retire_lifecycle`/`retire_bridge`, but production
relies on the timeline lifecycle generation plus the Qt gate:
`retire_lifecycle` has no production caller today, and a late Rust
settle for an old lifecycle is rejected on the Qt side rather than
projected into the next account. Resources (parked payloads,
reservations) are released only under the same retirement; a
retired operation is never answered as its successor.

### Retry rule for consumer authors

Non-idempotent operations are never automatically retried by the
bridge, and a consumer must not retry one on an unconfirmed failure:
a failed `sendRoomContent` (and an abandoned acknowledged send) may
already have been sent — resend only under the same `transactionId`
(the acknowledged-send contract above). Reads may be re-issued under
a **new** op id; the old id stays settled/tombstoned and its late
terminal is dropped. When in doubt, reconcile against authoritative
state (outbox snapshot, server fetch) instead of repeating the
mutation.

### Evidence

| Claim | Automated evidence |
|---|---|
| State machine, single winner, duplicate/stale/foreign rejection | `opoutcome` Rust tests: `state_transition_table_matches_the_contract`, `simultaneous_completion_race_has_exactly_one_winner`, `duplicate_finish_is_a_safe_no_op_with_bounded_diagnostics`, `a_retired_lifecycle_and_a_reused_bridge_cannot_settle_another_operation` |
| Admission reserves before effects; busy/duplicate/poisoned refusal; slot held through indeterminate and until consumed | `admission_refuses_before_effects_and_holds_the_slot_through_indeterminate`, `duplicate_admission_of_one_key_is_refused_without_a_second_record`, `a_poisoned_ledger_refuses_admission_instead_of_reporting_success`, `delivery_full_budget_survives_a_progress_flood_and_refuses_a_new_start` |
| Correlated-spawn panic / pool-failure / guard-drop settles one sanitized terminal; typed success emits no generic (groups a/b only) | `correlated_spawn_panic_before_first_poll_settles_one_terminal`, `correlated_spawn_panic_after_yield_settles_one_terminal`, `correlated_spawn_pool_failure_settles_one_terminal`, `correlated_spawn_normal_completion_emits_no_generic_terminal`, `dropping_a_guard_before_spawn_settles_the_reservation_as_a_panic`, `the_generic_envelope_carries_only_allow_listed_labels` |
| Reserved lane survives floods, consumes once, refuses when full | `delivery_reserved_terminals_survive_a_legacy_flood_and_consume_once`, `terminal_queue_overflow_frees_parked_bytes`, `a_full_terminal_lane_refuses_a_media_read_before_it_starts`, `a_full_completion_ledger_refuses_a_room_policy_mutation` |
| Qt normalization: refusal queued after return, tentative/duplicates/indeterminate-late/retirement | `operation-ledger` (`tests/OperationLedgerTest.cpp`): `synchronousRefusalIsQueuedAfterReturnAndLateTerminalIsDropped`, `tentativeTerminalIsRejectedUntilTheCallerOwnsTheOperation`, `duplicateTypedAndGenericEventsSettleOnce`, `lateSuccessAfterIndeterminateSettlesOnce`, `retirementDropsPendingOwnershipAndRejectsLaterTerminals`, `tombstonesStayBoundedAndSuppressOnlyTrackedIds` |
| Per-family typed terminals and generic-failure dispatch | `operation-ledger` family cases (rooms, identity, auth/export, calls, RTC) and the Rust `*_is_one_correlated_terminal` / `*_is_one_reserved_typed_terminal` cases, which live in `rust/src/lib.rs` and `rust/src/aboutinfo.rs` (call/RTC outcome cases: `rust/src/calls.rs`, `rust/src/rtc.rs`) |
| Inventory completeness, ignored returns, residual fence | `ffi-wrapper-contract` (`tests/FfiWrapperContractTest.cpp`) over `docs/ffi-operation-inventory.md` |

The Qt cases drive the real `RustSdkMatrixClient` signals that QML
and controllers consume (e.g. `ownDisplayNameChanged`,
`roomJoinFinished`, `callSendFinished`), including their failure
states; they are not live-server or live-GUI runs.

## Initial sync capability (v0.4.6)

`MatrixClient::initialSyncDone()` is a *non-pure* virtual that
defaults to `true`. Backends that synthesise state immediately
(the Mock backend has all its rooms at construction time) can
leave the default. Backends that need to talk to a homeserver
before rooms are known (`CppHttpMatrixClient` — and later the Rust
SDK backend) must override:

- Return `false` after login / restoreSession, before the first
  `/sync` response is parsed.
- Flip to `true` when the first response is fully processed, even
  if the response contained zero rooms.
- Reset to `false` on `clearLocalSession` / logout.
- Emit `initialSyncDoneChanged()` on every transition.

`AppController::initialSyncDone` re-exposes this to QML so the
room list can say "Loading rooms…" while it's `false` and switch
to a proper empty state (or the list itself) after.

## Login lifecycle & the screen transition

`AppController::onLoginSucceeded` is the single point that flips
`currentScreen` from Login to Main and starts sync. It is connected
to `AuthManager::loginSucceeded`, which is a re-emit of
`MatrixClient::loginSucceeded(userId)` after `AuthManager` clears its
own "logging in" state. Any backend that emits `loginSucceeded`
should have `isLoggedIn()` return `true` **before** the emit, since
`AppController::onLoginSucceeded` may inspect it during startSync
routing (v0.4.5 makes the transition robust with an explicit
`Connections` re-trigger in QML, but keeping this invariant simple
saves debugging time).

## What backends do NOT own

- Screen navigation, current room, current screen.
- Composer draft state.
- Room ordering rules (the model can sort).
- Notification presentation.
- Space filter state (`SpaceManager::activeSpaceId`).
- Which SecretStore backend is used.

## Account switching, live accounts and store ownership

Multi-account is implemented: one `MatrixClient` is bound to the active
account, and with Labs live accounts (`SessionPool` in
`src/accounts/SessionPool.{h,cpp}`) one `BackgroundSessionHost` may run per
pinned account in the same process. `StoreOwnershipRegistry`
(`src/accounts/StoreOwnershipRegistry.h`) enforces one store, one handle: a
store another handle opened, is opening or has not confirmed closed is
refused rather than opened twice.

Backends must not hold static or global state that assumes a single
account. `CppHttpMatrixClient` uses a per-instance
`QNetworkAccessManager`, which is fine.

### Switch sequence

`AppController::switchToAccount` never reconstructs a client that can be
promoted, and never opens the outgoing account's store while the outgoing
foreground still holds it (`src/app/AppController.cpp`;
`tests/AccountSwitchTest.cpp`).

1. **Choose the path.** `beginLiveAccountSwitch()` uses warm adoption when
   `SessionPool::canAdopt(target)` is true. Otherwise, if the pool holds
   the target's store or a keyring write of its sign-in is still in flight
   (`holdsSignIn()`), it calls `SessionPool::releaseForForeground()` and
   completes the switch asynchronously from its answer. A target the pool
   does not hold switches cold on the spot.
2. **Check the sign-in** (cold path). `signInStateFor()` distinguishes a
   usable token from a genuinely absent one (`Gone`), a keyring that holds
   this device's items but cannot return them (`KeyringLost`) and an
   unreadable keyring (`Unreadable`). Only the first proceeds.
3. **Detach the current local session** with `detachSession()`. A refusal
   (a sign-out is in flight) aborts the switch and leaves the current
   account in front.
4. **Adopt the warm handle.** `SessionPool::takeForAdoption()` re-checks
   the host (Running, initial sync done, not retiring, custody settled, no
   network route), bumps the account epoch, removes the host, moves its
   registry record Host -> Foreground on the same serial and returns a
   `LiveSessionTicket` (`src/accounts/LiveSessionTicket.h`). The backend's
   `adoptLiveSession()` takes ownership of the handle, begins a new
   lifecycle/handle generation and calls `mx_rust_bg_promote`
   (`rust/src/lib.rs`): background sync stops, the timeline lifecycle
   advances, the handle becomes Foreground, custody is detached, UI
   handlers are installed, stale queues are cleared, and a token-free
   `login_ok` with `adopted:true` carries the unchanged build profile.
   `tests/RustSessionLifecycleTest.cpp` and the Rust tests
   `a_running_background_handle_is_promoted_in_place_to_the_foreground` /
   `a_handle_profile_carries_only_safe_build_facts_across_promotion` cover
   this.
5. **Fall back honestly.** If the pool refuses the host or the handle
   refuses promotion, the handle is retired (tokens handed back) and the
   cold `restoreSession()` path runs. `supportsLiveAdoption() == false`
   always takes the cold path; the pool never hands a live handle to a
   backend that cannot take it.
6. **Cold store handback.** `releaseForForeground()` retires the host and
   waits up to `kStoreCloseBudgetMs` (15 s) for the store latch. It answers
   `Free` only when the close is confirmed and no keyring write of that
   account has landed late; otherwise `StoreBusy` refuses the switch with
   a user-facing message and changes nothing. A release whose switch never
   brought the account to the front is given back with `abandonRelease()`
   so its pin can restart it. A `Starting` host is retired only after its
   login result.
7. **Outgoing account.** A pinned outgoing foreground is not demoted in
   place: after its store closes it restarts as an ordinary background
   host the cold way. A promoted client is never rebuilt to make that
   happen.

Ownership and staleness rules that fall out of this:

- Every account has an epoch (`SessionPool::epochFor()`), bumped on retire
  and adoption. Late host summaries and inbox rows, parked opens and
  switch completions are scoped to that epoch (or to the captured account)
  and are dropped when it has moved (`AccountActivityModel`,
  `UnifiedInboxModel`, `AppController`).
- A background host opens only the store its account record names and
  never creates a missing crypto store. A removed or revoked account is
  never restarted, and an account removed while a keyring write is in
  flight cannot run in the background until restart.
- `detachSession()` is local-only. Server sign-out belongs to `logout()`
  and account removal; neither is implied by a switch.

### Restoring without the server

`build_client_for_restore()` (`rust/src/lib.rs`) opens an account whose
homeserver URL is recorded beside its store without waiting for that server.
Discovery runs without opening the store and gets a 750 ms head start; an
answer in that time is used, so a moved delegation is followed at once.
Otherwise the client is built from the recorded URL,
`session_restored_offline` is reported, and discovery finishes in the
background. A different answer replaces the record for the next restore; the
live client is never repointed. An account without a record still waits up to
10 s for discovery, and an unavailable network route refuses both paths before
any store opens.

### Memory admission

`SessionScheduler` (`src/accounts/SessionScheduler.{h,cpp}`) admits new
background hosts from an injected `MemorySample {rss_bytes, total_bytes,
available_bytes, valid}`. The RSS ceiling is `max(1536 MiB, total/4)`;
pressure starts when RSS exceeds it or available memory is below 10% of
total. It clears only after RSS is below 90% of the ceiling and available
memory is above 12%, for two consecutive samples. An invalid or unsupported
sample is `unknown`, not a healthy reading, and does not clear an existing
pressure latch.

Pressure blocks only new background starts: already-running hosts keep
running, a foreground release/switch still proceeds, and cached account
records remain readable without the keyring. `SessionPool::admit()` checks
before the keyring read and re-checks after the asynchronous read, so a
pressure change during the read leaves no store claim. Covered by
`tests/SessionPoolTest.cpp`:
`memoryAdmissionAppliesBothLimitsAtTheBoundary`,
`memoryPressureNeedsTwoRecoverySamplesAndAnUnknownSampleDoesNotClearIt`,
`memoryPressureNeverStopsARunningHost`,
`memoryPressureBlocksANewStartBeforeTheKeyringRead`,
`memoryPressureDuringTheKeyringReadLeavesNoStoreClaim`,
`aForegroundReleaseStillWorksUnderMemoryPressure`,
`clearingMemoryPressureAdmitsEachPendingHostOnce`.

### Credentials unavailable

Credential availability is classified as present, absent or temporarily
unavailable. `AppController::SignInState` carries the consequence to the
switch (`Usable`, `Gone`, `KeyringLost`, `Unreadable`), and the background
pool reports `NeedsSignIn`, `KeyringLocked` or `OpenToFinishSetup`; the UI
must not render the locked/unavailable states as an expired sign-in.
`SettingsManager::hasAccessTokenFor()` is a conservative compatibility
predicate with a positive presence cache, not an orphan detector. The
cache is cleared on SecretStore replacement, explicit clears, sign-out and
removal, but a failed read never invents a token, and
`AccountManager::needsSignIn()` checks `secretBackendUnavailable()` after
the cached predicate, so a locked keyring is never treated as "no
account". `keyringItemsDirectlyReadableFor()` and
`secretsWrittenHereForRecordedDevice()` separate a keyring that cannot
return this device's items from a token that really is gone
(`src/app/SettingsManager.cpp`, `src/auth/AccountManager.cpp`).

An unavailable keyring preserves the account record, store and tokens: no
automatic sign-out, store deletion or cleanup follows a false read. A
switch to such an account is refused with the keyring message rather than
the expired-sign-in one; the background pool reports `KeyringLocked` and
retries after the backend reports itself readable. A fallback secret store
that cannot vouch for its own misses is `missesAreInconclusive()`, and a
miss there is not proof that a credential is absent. Written credentials
are cleared only by an explicit sign-out, removal or replacement of this
install's stored items. Covered by `tests/AccountSwitchTest.cpp`
(`aLockedKeyringIsNotAnExpiredSignIn`,
`aKeyringThatLocksAfterAPresenceCheckStillRefusesTheSwitch`,
`aMachineWithNoKeyringStillSwitchesAccounts`,
`anAccountWithNoTokenAndAReadableBackendIsStillExpired`),
`tests/KeyringPauseTest.cpp` (`aFailedReadIsLockedNeverNoAccount`,
`aFailedWriteIsReportedAndDeletesNothing`,
`aLockedKeyringPausesStartsUntilItIsReadable`) and
`tests/SessionDiagnosticsTest.cpp`
(`reportDistinguishesLockedKeyringFromAbsentCredential`,
`reportSeparatesAdoptedProfileFromPendingTrust`).

### Status

Implemented in source and covered by the automated tests above; the
adoption and handback transitions are also covered by
`tests/CrossAccountOpenTest.cpp`
(`aRunningLiveAccountIsAdoptedWarmWithoutRetiringIt`,
`aLiveAccountIsFreedBeforeTodaysSwitch`,
`aPinnedOutgoingAccountResumesAsABackgroundHostAfterAWarmSwitch`,
`aStoreThatWillNotCloseRefusesAndChangesNothing`,
`aKeyringLockedTargetRefusesWithoutSwitching`). Live behaviour is **NOT
TESTED**: a real-server check still needs two saved accounts with the
second pinned, a warm switch (same store serial, no second SDK build), a
refused/busy cold switch, a restart, and a locked keyring. A mock test,
compile or launch is not evidence for that lane.
