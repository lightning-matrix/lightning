# Outbox and transfers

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
| Full media, playable video, poster, star | `fetchMedia` → `rooms::media_fetch` → `mediafetch` | same; encrypted sources decrypt inside the SDK and cache only in the account-keyed SDK media store | same | `mediafetch::tests`, `MediaBridgeTest` |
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
