# Outbox and transfers

## SDK send queue capabilities

The matrix-sdk 0.18 send queue is the only owner of queued Matrix sends and
their transaction ids. Lightning adds no second queue and no message-body
journal (`rust/patched/matrix-sdk-0.18.0-lightning/src/send_queue/`).

**Persistence owner.** `RoomSendQueue::send()` writes the request to the
client's SDK state store (`save_send_queue_request`) before it returns a
`SendHandle`. Attachment bytes live in the SDK media store. "Enqueue
acknowledged" therefore means *stored locally under a transaction id*; it is
not remote acceptance. A send is accepted only when the queue emits
`SentEvent { transaction_id, event_id }`.

**Snapshot and updates.** `SendQueue::subscribe()` is a client-wide broadcast
of `SendQueueUpdate { room_id, update }`. `RoomSendQueue::subscribe()` returns
`(Vec<LocalEcho>, Receiver<RoomSendQueueUpdate>)`: a snapshot followed by
per-room updates (`NewLocalEvent`, `ReplacedLocalEvent`,
`CancelledLocalEvent`, `SendError`, `RetryEvent`, `SentEvent`). Take the
subscription before reading the snapshot, or an update can fall between them.
`SendQueue::local_echoes()` returns `Result<BTreeMap<RoomId, Vec<LocalEcho>>>`.
It also instantiates a send queue for every room with unsent requests
(`for_room`), and a room queue spawned while the queue is enabled starts
sending: a global snapshot is not side-effect free.

**Empty is not healthy.** `local_echoes()` (and the startup respawn) swallow a
storage error while loading room ids and substitute an empty list:

```rust
self.client.state_store().load_rooms_with_unsent_requests().await.unwrap_or_else(
    |err| {
        warn!("error when loading rooms with unsent requests: {err}");
        Vec::new()
    },
);
```

So an empty result can mean an empty queue or an unreadable store. A projection
needs its own storage-health result and must keep the last known state while
reporting unavailable storage.

**Transaction id lifetime.** A transaction id is generated once at enqueue,
persists across recoverable retries, `unwedge()` and process restarts, and is
removed only when the request is sent or cancelled. It is public on
`LocalEcho.transaction_id`; `SendHandle` keeps its own copy private in 0.18, so
there is no public accessor and none may be invented by parsing `Debug`
output. A handle is obtained from the echo:
`LocalEchoContent::Event { send_handle, .. }`.

**Failure representation.** A transient failure (`5xx`, `429`, network) emits
`SendError { is_recoverable: true }`; the request stays in the store and the
room's queue disables itself until re-enabled. A terminal failure (`4xx` and
other permanent errors) persists a `QueueWedgeError` on the request, surfaced
as `LocalEchoContent::Event { send_error: Some(..) }`; the queue skips it
(a local patch; upstream 0.20 holds the room behind it), except when the access
token was rejected, which resumes in order after the refresh. A reaction the
server refused has no row to act on, so `wedgedsends.rs` removes it: quietly
for `M_DUPLICATE_ANNOTATION`, otherwise with a notice.
`SendHandle::unwedge()` clears the wedge and wakes the queue, but the room
queue must also be re-enabled or the wake is lost.

**Abort and un-wedge.** `SendHandle::abort()` on a still-unsent request removes
it from the store and returns `true`. On a request already in flight,
`cancel_event` does not remove it: it stores a dependent `RedactEvent` and
returns `true`, so the redaction is sent after the event if the send succeeds.
`abort_if_unsent()` instead aborts the in-flight request itself and reports
whether it removed a queued request (`RemovedQueued`) or aborted an
in-flight one (`AbortedInFlight`): the sending task holds a cancel trigger
for event and upload requests, drops the request future (closing the HTTP
connection), and the request is removed from the store so it is never
resent. The task then emits `CancelledLocalEvent`; if the response had
already arrived it wins the race and `SentEvent` is emitted instead.
Lightning's `cancel_unsent` (timeline and outbox) uses `abort_if_unsent()`
and waits for that confirmation: a queued removal is `Aborted`; an
in-flight abort is `TooLate(event_id)` when the response had already
arrived and `TooLate(None)` — an unknown outcome, since the server may
have accepted the request before its future was dropped — when the
cancellation update arrives; a send error retries the abort and is
`Aborted` only if that removal succeeds. A lagged or closed update channel
is likewise `TooLate(None)`. After `SentEvent` the request is gone and
`abort()` returns `false`.
Aborting a sent event must never silently become a redaction.

**Send routes.** Reaching the queue today:

- timeline text and replies (`Timeline::send` / `send_reply`);
- timeline and thread attachments, explicitly with `.use_send_queue()`;
- the bounded acked text path (`mx_rust_send_text_acked` →
  `sendrecovery::enqueue_watched` / `settle_acked`).

Not reaching the queue: `mx_rust_room_send_message` (`Room::send`) and
`mx_rust_room_send_attachment_bytes` (`Room::send_attachment`) send directly;
redactions use `Room::redact`.

**Send order.** Messages of one room, or of one thread, leave in the order the
user pressed Send. Every send goes through that room's or thread's lane in
`TimelineRegistry`, and a message that is still being prepared (a paste being
encoded, a file being copied, stripped or waiting for its poster, a spoiler
upload, a GIF download, a recording being finalized, a text held for Undo)
reserves its place there when Send is pressed (`MatrixClient::reserveSendPlace`,
`rust/src/sendorder.rs`). The send made inside a `SendPlaceScope` fills the
place. Every path that ends without a send must call `endSendPlace`: removal,
failure, undo, sign-out, account change. A place whose release was lost expires
after five minutes at the head of its lane, and other lanes never wait. Tray
rows are dispatched by `Entry::sendTurn`, taken together with the place: a row
must never wait for the result of one whose place is later. A retry takes a new
turn.

A message that leaves after its room or thread was closed (an attachment
prepared late, a text or reply held for Undo) is sent on a timeline built for that one send (`TimelineRegistry::sending_timeline`),
so it carries the same content and relations as with an open view. The room must
have been opened in this session and still be joined, and nothing is sent once
the session ended. `attachment_send_result` then has no `room_generation`.

A text or reply that could not be queued has no row to retry from.
The composers send inside a `TextSendScope`; `MatrixClient::textSendFailed`
names that id and `DraftStore` puts the text back, as it was written, above
whatever that conversation's draft holds by then. `textSendSettled` ends the
wait: the queue took the text, or the user cancelled it. Texts held for
Undo are sent before a quit, an account switch or a sign-out; if the session
ends without that, `saveOnLogout` keeps those of unencrypted rooms.

An account switch does not start while something already sent is still being
prepared (`AppController::sendsInPreparation`). The account in front stays live
for up to five seconds and the switch then runs; a switch asked for meanwhile is
queued behind it, and held back until the account reached first has run its
notification actions or they expire (not when that account must first be
released from the background: the action is then dropped with its notice). The user can cancel the wait. If the
preparation takes longer the switch is refused with a message, and only a second
switch by the user leaves behind the sends that message was about, never later
ones: each send has a serial (`src/models/SendSerial.h`). Code that looks at the
switch state right after asking for a switch must treat `accountSwitchWaiting`
like `accountSwitching`.

A text waiting behind a place is not in the SDK queue yet. The view shows it as
a `sending` row with a `waiting:` transaction id after the SDK's rows
(`drop_waiting` removes those rows before the SDK appends); cancelling it drops
it, and shutdown releases all places and gives the lanes up to a second to reach
the stored queue.

**Retry paths that need an open timeline.** `TimelineRegistry::retry_send` and
`cancel_send` call `timeline_for(&room_id)` and locate the handle from the open
timeline's items; `TimelineModel::retrySend`/`cancelSend` invoke them with a row
transaction id. An account-wide outbox cannot use these for a room that is not
open; it must resolve the handle from `local_echoes()` within the same account
and lifecycle.

**Startup respawn.** `resume_unsent_requests()` calls
`respawn_tasks_for_rooms_with_unsent_requests()` after login and OAuth restore.
It starts a send task for every stored room with unsent requests, but returns
early when the send queue is globally disabled. Persisted requests are
otherwise only picked up when their room queue is opened for the first time.

**Unknown outcome.** The client can see a failure (timeout or lost response)
after the homeserver already accepted the event. The queue then either keeps
the request (recoverable failure, resent with the same transaction id) or
wedges it (unreadable/permanent error). Neither state proves the event is
absent, so the outbox must expose "outcome unknown" rather than "failed" or
"sent"; only a `SentEvent` or a reconciled event id proves acceptance. The
server deduplicates by transaction id, so resending the same id is safe.

## Attachment routes and source identity

Contract: the bytes the user reviewed are the bytes handed to the SDK. A
pathname, a length or a last-modified time is not content identity, and hashing
a path before reopening it still leaves the reopen race. A route either owns a
byte copy (a `QByteArray`, or an app-owned rendition file written at review
time) or reopens a user path later.

| Route | What reaches the backend | Identity | FFI |
|---|---|---|---|
| Composer file, main room | `Entry::artifactPath`; a metadata strip may replace it with a temp copy made at dispatch | owns the reviewed copy | `mx_rust_timeline_send_attachment` → `timeline::send_attachment`, `AttachmentSource::File` on the artifact |
| Composer file, thread | `Entry::artifactPath` | owns the reviewed copy | `mx_rust_thread_send_attachment` → `rooms::send_thread_attachment_path`, `AttachmentSource::File` on the artifact |
| Composer file, spoiler | `Entry::artifactPath`, or in-memory data for an in-memory entry | owns the reviewed copy | `mx_rust_send_spoiler_media` → `spoiler::prepare_spoiler` (path or `Data`), then the room's send path |
| Video, main room and thread | `Entry::artifactPath`; the poster was captured from that copy | owns the reviewed copy | `mx_rust_timeline_send_video` or `mx_rust_thread_send_video`, `AttachmentSource::File` on the artifact |
| Voice message | path to the recorder's 0600 temp file | reopens the file; the thread route reads it into a `Vec` in Rust | timeline/thread voice FFI |
| Clipboard / pasted image | `Entry::data` (also registered in `StagedImageStore`) | owns bytes; strip transforms the owned buffer | `mx_rust_timeline_send_attachment_bytes`, `mx_rust_thread_send_attachment_bytes` or the captioned byte entry, `AttachmentSource::Data` |
| Drag-and-drop or document-portal file | resolved URL is copied to `Entry::artifactPath` | same as a composer file | same as a composer file |
| Folder archive | zip built in memory from the reviewed `folderarchive::Review` snapshot | owns bytes | byte FFI, `AttachmentSource::Data` |
| Edited image (crop, rotate, strokes) | the app-owned edit rendition (`editPreviewPath`/`reviewedPath`) | owns the rendition; the original is never reopened | path FFI, `AttachmentSource::File` on the rendition |
| Inspected photo | prepared copy under the media scratch root (`reviewedPath`) | owns the reviewed copy | path FFI, `AttachmentSource::File` on the copy |
| Metadata strip on an ordinary image | temp copy produced at dispatch from `Entry::artifactPath` | strips the reviewed copy | path FFI, `AttachmentSource::File` |
| Scheduled send | `prepare_scheduled_media` reads `Entry::artifactPath` and uploads while scheduling | reads the reviewed copy at scheduling, not at the delayed send | `mx_rust_prepare_scheduled_media` → `spoiler::prepare_spoiler` |
| Forward, ordinary media | bytes fetched through `MediaBridge` for that operation | owns bytes | `mx_rust_room_send_attachment_bytes` (`rooms::send_attachment_bytes_to_room` → `RoomSendQueue::send_attachment`, no open timeline needed); fallback `mx_rust_timeline_send_attachment_bytes` |
| Forward, spoiler | the same fetched bytes, sent with the spoiler flag | owns bytes | `mx_rust_send_spoiler_media` with an empty path and empty thread root, so `prepare_spoiler` uses the `Data` branch in the target room only |
| Provider GIF | bytes returned by `GifSendController::onGifDownloadFinished` after `gifDownload` | owns bytes for that operation | `mx_rust_timeline_send_attachment_bytes` or `mx_rust_thread_send_attachment_bytes` |
| Local or saved GIF | `GifSendController::startLocal` re-reads the app cache by id at send and validates it | bytes read at send from an app-owned cache, not a reviewed file | `mx_rust_timeline_send_attachment_bytes` or `mx_rust_thread_send_attachment_bytes` |

Ownership: the attachment model owns `Entry::data` and rendition files and
releases them when the entry leaves the tray (removal, room switch, sign-out,
accepted send), together with its `StagedImageStore` token; a row still
`dispatching` keeps its artifact in a retirement owner until the result or the
dispatching backend generation retires. `ImageSendPrep`
tracks each stripped directory by operation id and removes it after
`attachment_send_result`; `VoiceRecorder` removes its temp file after the same
result or on failure. `GifSendController` owns a provider GIF's bytes only
until the send call returns. Rust copies `Data` bytes into a `Vec`; for `File`
it checks that the path is a regular, non-empty file and then hands the path to
the SDK, which opens and streams it.

The SDK send queue owns an accepted attachment separately from C++. Once
`use_send_queue()` accepts the event, its media store holds the payload for
retry and persistence, even if the C++ entry is gone; `attachment_send_result`
reports that queue acceptance, not remote delivery, and carries `accepted` with
the local echo's `transaction_id`. C++ releases its artifact on that result,
and retrying after acceptance is an SDK transaction retry, never a re-read of
the original path. `sendsAbandoned` is the UI detach only: the artifact moves
to a retirement owner tagged with the dispatching session generation and is
removed when `backendRetired` names that generation, after the retired backend
has run shutdown. A newer session's artifact is never released by an older
generation's retirement, and a send whose terminal is lost stays unresolved
instead of reopening the original path. A `File` source is read by the SDK
before it queues the event, so a replacement written after review is never the
payload.

`AttachmentQueueTest` and `AttachmentOrderTest` compare the captured transmit
bytes to the reviewed copy for a main-room file, a same-length rewrite, an
in-place mutation, a symlink retarget, an unreadable source, a thread file, a
spoiler file, a metadata-stripped image, a video mutated during poster
preparation and a scheduled file. The inspected-photo, edited-image, clipboard
and folder archive routes send owned bytes or an owned rendition. Portal
revocation is exercised only as an unreadable source, where dispatch fails
explicitly.

## Transfer routes

The SDK owns every queued upload and its transaction id. An attachment send
is queued: the SDK media store receives the whole payload and the request is
written to the SDK request store before the call returns.
`attachment_send_result { ok: true }` means **accepted into the local queue**,
not delivered; delivery is the SDK queue's `SentEvent`/remote echo. This holds
for timeline sends and for `rooms::send_attachment_bytes_to_room`
(`RoomSendQueue::send_attachment`, used by forwarding and captioned pasted
bytes, and it needs no open timeline). Spoiler and scheduled-send uploads
still run directly before their event is queued.

Ownership: a queued route's bytes move from the composer entry (path or
`QByteArray`) into the SDK media store plus request store at enqueue, so the
source path is no longer needed after `ok: true`. The composer tray row is
removed on `ok: true`.

### Uploads

| Route | Backend path | Kind / completion | Retry | Fixture or gap |
|---|---|---|---|---|
| Main-room file or image | `sendAttachment` → `mx_rust_timeline_send_attachment` → `rooms::send_attachment_path` → `timeline::send_attachment` (`AttachmentSource::File`) | queued; upload progress is timeline `NotSentYet`; `attachment_send_result` = queue acceptance | SDK keeps the transaction for transport retries; the tray's Retry after a failed dispatch is a new op and upload | `AttachmentQueueTest`, `AttachmentOrderTest` |
| Main-room video | `sendVideo` → `rooms::send_video_path` (poster uploaded with the event) | queued | as above | `AttachmentQueueTest`, `AttachmentOrderTest` |
| Main-room voice | `sendVoiceMessage` → `rooms::send_voice_path` (recorder temp file reopened, removed after the result) | queued | as above | `AttachmentQueueTest` voice failure cases |
| Thread file/image/video/voice/bytes | `sendThreadAttachment*`, `sendCaptionedAttachmentBytes` → `rooms::send_thread_*` → `timeline::send_thread_attachment` (opens a transient thread timeline if needed) | queued through the thread timeline | as above | `ThreadControllerTest`, `AttachmentOrderTest` |
| Pasted/clipboard bytes, no caption | `sendAttachmentBytes` → `timeline::send_attachment` (`AttachmentSource::Data`) | queued | as above | `AttachmentQueueTest`, `GifSendControllerTest` (same FFI) |
| Pasted/clipboard bytes, caption, no reply | `sendAttachmentBytesToRoom` → `mx_rust_room_send_attachment_bytes` → `rooms::send_attachment_bytes_to_room` → `RoomSendQueue::send_attachment` (no open timeline needed) | queued; `ok: true` = local echo and transaction stored | SDK keeps the transaction for transport retries; the tray Retry after a failed dispatch is a new op and upload | `AttachmentQueueTest::aClipboardImageTakesTheTextAsItsCaption`; new: `rooms::member_freshness_tests::a_room_attachment_after_a_5xx_keeps_one_transaction_and_is_accepted_once` |
| Pasted/clipboard bytes, caption, reply target | `sendCaptionedAttachmentBytes(room, "", ..)` (`MessageComposer.cpp:599`) → `mx_rust_timeline_send_attachment_bytes` (`RustSdkMatrixClient.cpp:11224`) → `rooms::send_attachment_bytes` → `timeline::send_attachment` (`AttachmentSource::Data`, reply relation) | **queued**; `attachment_send_result` = queue acceptance; the reply relation and caption are the SDK's | SDK keeps the logical transaction across transport retries; the tray Retry after a failed dispatch is a new op and upload | `AttachmentQueueTest::aPastedImageInAReplyOrThreadIsOneCaptionedEvent` covers route selection; no failure fixture for this branch (gap — it shares the queue path above) |
| Forward, non-spoiler | media fetched through `MediaBridge`, then `sendAttachmentBytesToRoom` (queued, no open timeline needed); backends without it use `sendAttachmentBytes` (queued) | queue acceptance; local echo and transaction retained | SDK keeps the transaction for transport retries | `ForwardMessageTest`; new Rust route case above |
| Spoiler media | `sendSpoilerMedia` → `timeline::send_spoiler_media` → `spoiler::prepare_spoiler` uploads directly (encrypted in an encrypted room), then `spoiler::queue_spoiler` → `send_queue().send_raw` | hybrid: upload direct, event queued; `ok: true` = uploaded and queued, not delivered | SDK retries the event; a failed upload/queue attempt is a new op and upload | `AttachmentOrderTest` spoiler routing; new: `spoiler::tests::a_refused_spoiler_upload_reports_failure_and_queues_nothing`. Forwarded spoilers enter here from `ForwardController.cpp:616` (`sendSpoilerMedia`), not the direct forward path |
| Scheduled send | `prepareScheduledMedia` → `rooms::prepare_scheduled_media` → `spoiler::prepare_spoiler` uploads now; the delayed event is then submitted with its transaction id | `scheduledMediaPrepared` / `attachmentQueueFinished` = uploaded and content prepared; the delay answer is the separate `scheduled_send_result` (or the local queue) | scheduling retry re-submits the prepared content; a prepare retry uploads again | `ScheduledSendTest` |
| GIF | `gif_download` direct HTTPS (bounded size, timeout, provider hosts and redirects), then `sendAttachmentBytes` (`AttachmentSource::Data`) | download completion is `gif_download_result`; the send is queued, but `GifSendController` reports success when it gets an op id and does not observe the later `attachment_send_result` | download retry is a new download; send retry is a new op | `GifSendControllerTest`, `GifSendControllerDedupTest`; **gap:** a late send failure is not shown in the GIF picker |

Queued transport failures (`5xx`, `429`, network) stay in the SDK queue and
do not emit `attachment_send_result`; that callback only reports the enqueue
outcome, and its `category` is always `rejected`. A failed enqueue (including
a full or unwritable media store) emits `ok: false`, `accepted: false` and an
empty transaction, so C++ keeps the row and never reports success. The room
attachment result carries the lifecycle so a stale result is dropped.

### Downloads and saves

| Route | Backend path | Kind / completion | Retry | Fixture or gap |
|---|---|---|---|---|
| Image, avatar, thumbnail, animated probe | `fetchMxcThumbnail` → `mediafetch::get_avatar_bounded` / `get_media_content_shared` | bounded one attempt per request, coalesced per source/format/cache/timeout; `mediaReady` or `mediaFailed` with category | `MediaBridge::retry` starts a new fetch; no offset | `mediafetch::tests` 500/429/fallback/cache/breaker cases |
| Full media, playable video, poster, star | `fetchMedia` → `rooms::media_fetch` → `mediafetch`; a press on play or a save streams through `mediastream` (`media_progress`, gives up on silence) | same; encrypted sources decrypt inside the SDK and cache only in the account-keyed SDK media store | same | `mediafetch::tests`, `MediaBridgeTest` |
| Downloads folder / Save As | `DownloadsController::download`/`saveAs` → `MediaBridge::saveInto`/`saveAs` → fetch then atomic temp write and rename | `saveCompleted` / `saveFinished(ok, message, mediaKey)` | **new fetch from the start**, new op id; a retry never continues from an offset | new: `DownloadsControllerTest::aFailedDownloadLeavesNoFile`, `aFailedDownloadIsRetriedAsAFreshFetch`; `MediaBridgeTest` write, cancel and conflict cases |
| Encrypted media | `MediaSource::Encrypted` through `mediafetch` | plaintext exists only in RAM and the account-keyed SDK media store; a user Save As is an intentional export | as above | `mediafetch` plain/encrypted coalescing cases |
| GIF download | `gifs::gif_download` direct HTTPS | `gif_download_result`; category from timeout/size/blocked/network/provider | a new download | `GifSendControllerTest` |

### Resume support: unavailable

Byte-offset upload and download resumption are **unavailable**, not merely
unimplemented UI:

- `grep -rn 'Content-Range' rust/src rust/patched/matrix-sdk-0.18.0-lightning/src /nix/store/v14d95wmijgyzkp639355j8w394rw4ng-matrix-sdk-ui-0.18.0/src`
  matches no media code (the only `Range` hits are `roomexport` time/limit
  windows).
- Upload is whole-body: `Media::upload(content_type, data: Vec<u8>)`
  (`rust/patched/matrix-sdk-0.18.0-lightning/src/media.rs:200`) and
  `RoomSendQueue::send_attachment(.., data: Vec<u8>, ..)`
  (`.../send_queue/upload.rs:199`). `send_attachment_bytes_to_room` likewise
  hands one `Vec<u8>` to the queue (`rust/src/rooms.rs`).
- Download is whole-body: `Media::get_media_content(&MediaRequestParameters)`
  (`.../src/media.rs:418`) returns `Vec<u8>`; Lightning's `mediafetch` wraps
  that call and has no range parameter.
- Upload progress (`TransmissionProgress` / timeline `NotSentYet { progress }`)
  reports bytes of the current whole-body attempt. A reset progress value means
  a new attempt, not a resumed offset.

A retry reuses the SDK queue job and its logical transaction, but neither
direction can continue from a byte offset with the current SDK or wire calls.

### Download restart

A save writes a hidden sibling and only publishes the destination name after
the whole payload is on disk, so a failed or cancelled write leaves no
partial file and an account switch drops the write and its completion.
Interrupted downloads survive a restart as an account-scoped descriptor
(media id, display name and type; no destination path and no file contents):
they appear as failed with "Interrupted when Lightning closed. Retrying starts
the download from the beginning." and Retry makes a new fetch from the start.
A Save As never replaces an existing file, including the one the dialog
offered to replace: it may have been swapped while the bytes were fetched or
staged. The save is published under a free numbered sibling instead. Publication
uses an atomic create-if-absent primitive: a hard link where available, else
a no-replace rename (`renameat2(RENAME_NOREPLACE)`/`renameatx_np(RENAME_EXCL)`)
or a no-replace move on Windows, with no copy fallback; a destination without
any of them fails rather than risk a partial or symlink-followed write. The
staged plaintext sibling has a short name independent of the destination (a
valid long UTF-8 name must not make staging exceed NAME_MAX), lives in the
chosen directory, is owner-only and is removed on every handled failure or
cancellation path. A save
dialog answered after a session or account change is dropped before any item,
fetch or settings write; pending descriptors are stored only under the account
that started them, and are restored after an account switch's cache clearing
without ordering a signed-out account's items into the new view.

## Outbox projection contract (REL-O02)

`rust/src/outbox.rs` holds a per-`RustClient` read model of the active
account's send queue. It is rebuilt when a session is installed and dropped on
logout/shutdown. Rows are keyed by `(room_id, transaction_id)`; a terminal row
is kept (bounded) so a duplicate terminal event stays one row and a cancel
after the send can answer `too_late`. If the SDK has requests for a room but no
room object, the projection uses its stored requests with actions disabled
and health `partial`. A failed state-store read keeps the previous rows and
sets health to `unavailable`. An active row that leaves the queue without a
terminal update becomes `unknown`.

Only `LocalEchoContent::Event` rows are projected; redactions and reactions are
not outbox messages. The SDK global broadcast carries no `MediaUpload` progress
(that event is per-room only), so the projection also forwards each room's own
send-queue channel for progress. Progress is bytes for the current attempt,
never acceptance: a retry or an SDK-internal restart begins again at zero, and
the row then carries `progress_restarted`. Store inventories have no live
attempt counters: preserve the last projected progress and recoverable error
until the SDK reports a new phase, failure or retry. Reconcile per-room
progress subscriptions after a global broadcast lag. Once both uploads finish
the SDK replaces the local echo with the real MXC source and queues the event;
that state is `uploaded` (media stored, event not accepted), not `sent`. A
`CancelledLocalEvent` can mean a dependent redaction was queued for an
in-flight send, so it does not settle an outbox cancel. Keep `cancelling`
until the action outcome or confirmed acceptance. Confirmed removals are
remembered in the bounded terminal history to reject stale inventories and
initial echoes; late progress or `sent` callbacks cannot re-add a removed row.

### FFI

```c
char *mx_rust_outbox_snapshot(void *client, unsigned long long op_id);
char *mx_rust_outbox_retry(void *client, const char *room_id,
                           const char *transaction_id,
                           unsigned long long op_id);
char *mx_rust_outbox_cancel(void *client, const char *room_id,
                            const char *transaction_id,
                            unsigned long long op_id);
```

Each returns `""` when dispatched or `"error: ..."` when there is no active
session. The answer arrives on the existing event poll as one `outbox_update`
object. Snapshot and both actions use the current account only; a
missing/stale `(room, transaction)` is a category, never a new send. Actions
capture the lifecycle at dispatch and are dropped if it changed.
An in-flight cancellation can report `unknown` while publication is unresolved.
Outbox cancellation uses the SDK's unsent-only guard and never schedules a
redaction.

### `outbox_update` schema

```json
{
  "type": "outbox_update",
  "action": "snapshot" | "update" | "retry" | "cancel",
  "op_id": 0,
  "lifecycle": 1,
  "revision": 3,
  "health": "healthy" | "partial" | "unavailable",
  "rows": [
    {
      "room_id": "!room:example.org",
      "transaction_id": "…",
      "thread_root": "$root" | null,
      "kind": "text" | "attachment" | "reaction" | "other",
      "preview": "in-memory text, at most 120 characters; empty for non-text",
      "attachment": {
        "mime": "image/png",
        "size": 4096,
        "filename": "display name only, no directory"
      } | null,
      "state": "queued" | "sending" | "uploaded" | "waiting_retry" |
               "action_needed" | "cancelling" | "sent" | "unknown",
      "progress": { "current": 0, "total": 0 } | null,
      "progress_restarted": false,
      "retryable": false,
      "cancelable": true,
      "error_category": "network" | "rate_limited" | "forbidden" | "invalid" |
                        "not_found" | "unrecognized" | "unsupported_media" |
                        "media_unavailable" | "unverified_devices" |
                        "verification_required" | "server_refused" |
                        "action_needed" | null,
      "retry_after_ms": 0 | null
    }
  ]
}
```

`op_id` echoes the caller's id (0 for unsolicited live updates). `revision`
strictly increases for each emitted state change. `uploaded` means the media
bytes are stored and the event is waiting for the server's `SentEvent`;
`progress_restarted` means the current upload attempt restarted at byte zero.
The SDK's `SendError` carries the recoverable flag and, when the homeserver
sends a `LimitExceeded` error, a `RetryAfter` delay or date. The projection
converts it with `rate_limit_facts` / `retry_after_to_ms` into
`retry_after_ms`, and clears the field on the next progress, retry, replace,
cancel or send update. No other retry-after time is projected.
`retry` adds `"category": "retried" | "too_late" | "not_found" | "unknown"`;
`cancel` adds
`"category": "removed" | "too_late" | "not_found" | "unknown"`. After a
`removed` cancel the row is gone; after `too_late` it is `sent`; after
`unknown` it is `unknown`.

Privacy: preview comes only from the queue's in-memory event content; it is
truncated, attachments keep a display name with any directory removed, and
nothing here is written to disk or logged. `error_category` is a fixed
category, never server text or identifiers.

## Transfer routes

The SDK owns every queued upload and its transaction id. "Queued" below is
`Timeline::send_attachment(..).use_send_queue()`: the SDK media store receives
the whole payload and the request is written to the SDK request store before
the call returns. `attachment_send_result { ok: true }` on those routes means
**accepted into the local queue**, not delivered; delivery is the timeline's
`SentEvent`/remote echo. "Direct" means the call uploads and sends over the
network without the send queue: `ok: true` there means the server accepted the
event, and there is no durable job or queue local echo.

Ownership: a queued route's bytes move from the composer entry (path or
`QByteArray`) into the SDK media store plus request store at enqueue, so the
source path is no longer needed after `ok: true`. A direct route's bytes live
only in Rust for the duration of the upload, and a failure drops them. The
composer tray row is removed on `ok: true` in both cases.

### Uploads

| Route | Backend path | Kind / completion | Retry | Fixture or gap |
|---|---|---|---|---|
| Main-room file or image | `sendAttachment` → `mx_rust_timeline_send_attachment` → `rooms::send_attachment_path` → `timeline::send_attachment` (`AttachmentSource::File`) | queued; upload progress is timeline `NotSentYet`; `attachment_send_result` = queue acceptance | SDK keeps the transaction for transport retries; the tray's Retry after a failed dispatch is a new op and upload | `AttachmentQueueTest`, `AttachmentOrderTest` |
| Main-room video | `sendVideo` → `rooms::send_video_path` (poster uploaded with the event) | queued | as above | `AttachmentQueueTest`, `AttachmentOrderTest` |
| Main-room voice | `sendVoiceMessage` → `rooms::send_voice_path` (recorder temp file reopened, removed after the result) | queued | as above | `AttachmentQueueTest` voice failure cases |
| Thread file/image/video/voice/bytes | `sendThreadAttachment*`, `sendCaptionedAttachmentBytes` → `rooms::send_thread_*` → `timeline::send_thread_attachment` (opens a transient thread timeline if needed) | queued through the thread timeline | as above | `ThreadControllerTest`, `AttachmentOrderTest` |
| Pasted/clipboard bytes, no caption | `sendAttachmentBytes` → `timeline::send_attachment` (`AttachmentSource::Data`) | queued | as above | `AttachmentQueueTest`, `GifSendControllerTest` (same FFI) |
| Pasted/clipboard bytes, caption, no reply | `sendAttachmentBytesToRoom` → `mx_rust_room_send_attachment_bytes` → `rooms::send_attachment_bytes_to_room` → `room.send_attachment` | **direct**; `ok: true` = event accepted by the server; no queue job, no local echo | user retry is a new upload and a new event transaction; no SDK job to reuse | new: `rooms::member_freshness_tests::a_refused_direct_room_attachment_leaves_no_queued_job`, `an_accepted_direct_room_attachment_leaves_no_queued_job` |
| Forward, non-spoiler | media fetched through `MediaBridge`, then `sendAttachmentBytesToRoom` (direct); backends without it use `sendAttachmentBytes` (queued) | direct on Rust; queue acceptance on mock fallback | direct: new upload/transaction per attempt | `ForwardMessageTest`; new Rust direct-route cases above |
| Spoiler media | `sendSpoilerMedia` → `timeline::send_spoiler_media` → `spoiler::prepare_spoiler` uploads directly (encrypted in an encrypted room), then `spoiler::queue_spoiler` → `send_queue().send_raw` | hybrid: upload direct, event queued; `ok: true` = uploaded and queued, not delivered | SDK retries the event; a failed upload/queue attempt is a new op and upload | `AttachmentOrderTest` spoiler routing; Rust upload-failure path has no route-level fixture (gap) |
| Scheduled send | `prepareScheduledMedia` → `rooms::prepare_scheduled_media` → `spoiler::prepare_spoiler` uploads now; the delayed event is then submitted with its transaction id | `scheduledMediaPrepared` / `attachmentQueueFinished` = uploaded and content prepared; the delay answer is the separate `scheduled_send_result` (or the local queue) | scheduling retry re-submits the prepared content; a prepare retry uploads again | `ScheduledSendTest` |
| GIF | `gif_download` direct HTTPS (bounded size, timeout, provider hosts and redirects), then `sendAttachmentBytes` (`AttachmentSource::Data`) | download completion is `gif_download_result`; the send is queued, but `GifSendController` reports success when it gets an op id and does not observe the later `attachment_send_result` | download retry is a new download; send retry is a new op | `GifSendControllerTest`, `GifSendControllerDedupTest`; **gap:** a late send failure is not shown in the GIF picker |

Queued transport failures (`5xx`, `429`, network) stay in the SDK queue and do
not emit `attachment_send_result`; that callback only reports the enqueue
outcome, and its `category` is always `rejected`. The direct route has neither
a room/lifecycle field on its result nor a local echo, so a result can arrive
after a room or account change; C++ guards with its own generation and tray
state, but the Rust event is not dropped. Its failures also collapse to
`category: "rejected"` with no network/permanent split.

### Downloads and saves

| Route | Backend path | Kind / completion | Retry | Fixture or gap |
|---|---|---|---|---|
| Image, avatar, thumbnail, animated probe | `fetchMxcThumbnail` → `mediafetch::get_avatar_bounded` / `get_media_content_shared` | bounded one attempt per request, coalesced per source/format/cache/timeout; `mediaReady` or `mediaFailed` with category | `MediaBridge::retry` starts a new fetch; no offset | `mediafetch::tests` 500/429/fallback/cache/breaker cases |
| Full media, playable video, poster, star | `fetchMedia` → `rooms::media_fetch` → `mediafetch`; a press on play or a save streams through `mediastream` (`media_progress`, gives up on silence) | same; encrypted sources decrypt inside the SDK and cache only in the account-keyed SDK media store | same | `mediafetch::tests`, `MediaBridgeTest` |
| Downloads folder / Save As | `DownloadsController::download`/`saveAs` → `MediaBridge::saveInto`/`saveAs` → fetch then atomic temp write and rename | `saveCompleted` / `saveFinished(ok, message, mediaKey)` | **new fetch from the start**, new op id; a retry never continues from an offset | new: `DownloadsControllerTest::aFailedDownloadLeavesNoFile`, `aFailedDownloadIsRetriedAsAFreshFetch`; `MediaBridgeTest` write, cancel and conflict cases |
| Encrypted media | `MediaSource::Encrypted` through `mediafetch` | plaintext exists only in RAM and the account-keyed SDK media store; a user Save As is an intentional export | as above | `mediafetch` plain/encrypted coalescing cases |
| GIF download | `gifs::gif_download` direct HTTPS | `gif_download_result`; category from timeout/size/blocked/network/provider | a new download | `GifSendControllerTest` |

### Resume support: unavailable

Byte-offset upload and download resumption are **unavailable**, not merely
unimplemented UI:

- `grep -rn 'Content-Range' rust/src rust/patched/matrix-sdk-0.18.0-lightning/src /nix/store/v14d95wmijgyzkp639355j8w394rw4ng-matrix-sdk-ui-0.18.0/src`
  matches no media code (the only `Range` hits are `roomexport` time/limit
  windows).
- Upload is whole-body: `Media::upload(content_type, data: Vec<u8>)`
  (`rust/patched/matrix-sdk-0.18.0-lightning/src/media.rs:200`) and
  `RoomSendQueue::send_attachment(.., data: Vec<u8>, ..)`
  (`.../send_queue/upload.rs:199`). The direct route likewise takes one
  `Vec<u8>` (`rust/src/rooms.rs:5544`).
- Download is whole-body: `Media::get_media_content(&MediaRequestParameters)`
  (`.../src/media.rs:418`) returns `Vec<u8>`; Lightning's `mediafetch` wraps
  that call and has no range parameter.
- Upload progress (`TransmissionProgress` / timeline `NotSentYet { progress }`)
  reports bytes of the current whole-body attempt. A reset progress value means
  a new attempt, not a resumed offset.

A retry can reuse the SDK queue job and its logical transaction, or repeat a
direct send as a new transaction, but neither direction can continue from a
byte offset with the current SDK or wire calls.

### Download restart

A save writes a hidden sibling and only publishes the destination name after
the whole payload is on disk, so a failed or cancelled write leaves no
partial file and an account switch drops the write and its completion.
Interrupted downloads survive a restart as an account-scoped descriptor
(media id, display name and type; no destination path and no file contents):
they appear as failed with "Interrupted when Lightning closed. Retrying starts
the download from the beginning." and Retry makes a new fetch from the start.
A Save As never replaces an existing file, including the one the dialog
offered to replace: it may have been swapped while the bytes were fetched or
staged. The save is published under a free numbered sibling instead. Publication
uses an atomic create-if-absent primitive: a hard link where available, else
a no-replace rename (`renameat2(RENAME_NOREPLACE)`/`renameatx_np(RENAME_EXCL)`)
or a no-replace move on Windows, with no copy fallback; a destination without
any of them fails rather than risk a partial or symlink-followed write. The
staged plaintext sibling has a short name independent of the destination (a
valid long UTF-8 name must not make staging exceed NAME_MAX), lives in the
chosen directory, is owner-only and is removed on every handled failure or
cancellation path. A save
dialog answered after a session or account change is dropped before any item,
fetch or settings write; pending descriptors are stored only under the account
that started them, and are restored after an account switch's cache clearing
without ordering a signed-out account's items into the new view.

## Attachment routes and source identity

Contract: the bytes the user reviewed are the bytes handed to the SDK. A
pathname, a length or a last-modified time is not content identity, and hashing
a path before reopening it still leaves the reopen race. A route either owns a
byte copy (a `QByteArray`, or an app-owned rendition file written at review
time) or reopens a user path later.

| Route | What reaches the backend | Identity | FFI |
|---|---|---|---|
| Composer file, main room | `Entry::artifactPath`; a metadata strip may replace it with a temp copy made at dispatch | owns the reviewed copy | `mx_rust_timeline_send_attachment` → `timeline::send_attachment`, `AttachmentSource::File` on the artifact |
| Composer file, thread | `Entry::artifactPath` | owns the reviewed copy | `mx_rust_thread_send_attachment` → `rooms::send_thread_attachment_path`, `AttachmentSource::File` on the artifact |
| Composer file, spoiler | `Entry::artifactPath`, or in-memory data for an in-memory entry | owns the reviewed copy | `mx_rust_send_spoiler_media` → `spoiler::prepare_spoiler` (path or `Data`), then the room's send path |
| Video, main room and thread | `Entry::artifactPath`; the poster was captured from that copy | owns the reviewed copy | `mx_rust_timeline_send_video` or `mx_rust_thread_send_video`, `AttachmentSource::File` on the artifact |
| Voice message | path to the recorder's 0600 temp file | reopens the file; the thread route reads it into a `Vec` in Rust | timeline/thread voice FFI |
| Clipboard / pasted image | `Entry::data` (also registered in `StagedImageStore`) | owns bytes; strip transforms the owned buffer | `mx_rust_timeline_send_attachment_bytes`, `mx_rust_thread_send_attachment_bytes` or the captioned byte entry, `AttachmentSource::Data` |
| Drag-and-drop or document-portal file | resolved URL is copied to `Entry::artifactPath` | same as a composer file | same as a composer file |
| Folder archive | zip built in memory from the reviewed `folderarchive::Review` snapshot | owns bytes | byte FFI, `AttachmentSource::Data` |
| Edited image (crop, rotate, strokes) | the app-owned edit rendition (`editPreviewPath`/`reviewedPath`) | owns the rendition; the original is never reopened | path FFI, `AttachmentSource::File` on the rendition |
| Inspected photo | prepared copy under the media scratch root (`reviewedPath`) | owns the reviewed copy | path FFI, `AttachmentSource::File` on the copy |
| Metadata strip on an ordinary image | temp copy produced at dispatch from `Entry::artifactPath` | strips the reviewed copy | path FFI, `AttachmentSource::File` |
| Scheduled send | `prepare_scheduled_media` reads `Entry::artifactPath` and uploads while scheduling | reads the reviewed copy at scheduling, not at the delayed send | `mx_rust_prepare_scheduled_media` → `spoiler::prepare_spoiler` |
| Forward, ordinary media | bytes fetched through `MediaBridge` for that operation | owns bytes | `mx_rust_room_send_attachment_bytes` (`rooms::send_attachment_bytes_to_room`, no open timeline needed); fallback `mx_rust_timeline_send_attachment_bytes` |
| Forward, spoiler | the same fetched bytes, sent with the spoiler flag | owns bytes | `mx_rust_send_spoiler_media` with an empty path and empty thread root, so `prepare_spoiler` uses the `Data` branch in the target room only |
| Provider GIF | bytes returned by `GifSendController::onGifDownloadFinished` after `gifDownload` | owns bytes for that operation | `mx_rust_timeline_send_attachment_bytes` or `mx_rust_thread_send_attachment_bytes` |
| Local or saved GIF | `GifSendController::startLocal` re-reads the app cache by id at send and validates it | bytes read at send from an app-owned cache, not a reviewed file | `mx_rust_timeline_send_attachment_bytes` or `mx_rust_thread_send_attachment_bytes` |

Ownership: the attachment model owns `Entry::data` and rendition files and
releases them when the entry leaves the tray (removal, room switch, sign-out,
accepted send), together with its `StagedImageStore` token; a row still
`dispatching` keeps its artifact in a quarantine until the result or
`sendsAbandoned`. `ImageSendPrep`
tracks each stripped directory by operation id and removes it after
`attachment_send_result`; `VoiceRecorder` removes its temp file after the same
result or on failure. `GifSendController` owns a provider GIF's bytes only
until the send call returns. Rust copies `Data` bytes into a `Vec`; for `File`
it checks that the path is a regular, non-empty file and then hands the path to
the SDK, which opens and streams it.

The SDK send queue owns an accepted attachment separately from C++. Once
`use_send_queue()` accepts the event, its media store holds the payload for
retry and persistence, even if the C++ entry is gone; `attachment_send_result`
reports that queue acceptance, not remote delivery, and carries `accepted` with
the local echo's `transaction_id`. C++ releases its artifact on that result,
and retrying after acceptance is an SDK transaction retry, never a re-read of
the original path. Clearing the composer or detaching an account while a send
is still dispatching keeps the artifact in a quarantine; it is released when
the result arrives or when the backend handle is gone (`sendsAbandoned`). A
`File` source is read by the SDK before it queues the event, so a replacement
written after review is never the payload.

`AttachmentQueueTest` and `AttachmentOrderTest` compare the captured transmit
bytes to the reviewed copy for a main-room file, a same-length rewrite, an
in-place mutation, a symlink retarget, an unreadable source, a thread file, a
spoiler file, a metadata-stripped image, a video mutated during poster
preparation and a scheduled file. The inspected-photo, edited-image, clipboard
and folder archive routes send owned bytes or an owned rendition. Portal
revocation is exercised only as an unreadable source, where dispatch fails
explicitly.
