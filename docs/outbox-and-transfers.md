# Outbox and attachment transfers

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
