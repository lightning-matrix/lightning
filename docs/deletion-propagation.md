# Deletion/redaction propagation

One authoritative redaction must produce one `MatrixClient::eventRedacted(roomId,
eventId)` per account generation, room and event, and every projection that
retained the event must then drop it, mark it unavailable, or stop the derived
work that used it. The signal is emitted by `RustSdkMatrixClient` for a redaction
the SDK accepted; a rejected redaction request is not a deletion. A late page,
search answer or decryption answer must not reintroduce content after the signal.

The keys below are the stable identity each projection uses for the event. A row
index is never an identity. Private exports (a room export written to a user
file, media saved with Save As) are outside automatic cleanup: a file already
handed to the user is not rewritten or deleted.

Disappearing-content expiry must request the ordinary redaction and rely on this
same `eventRedacted` invalidation path. It must not add a second projection
cleanup path or report a message gone before the server accepts the redaction.

| Projection | Source of truth | Key | Owner | Storage | Invalidation signal today | Stale-response risk | Tests |
|---|---|---|---|---|---|---|---|
| Main room timeline | SDK room timeline, mirrored by `RustSdkMatrixClient::m_timelines`; `TimelineModel` rows | room id + event id (`item_id` for non-event rows) | `TimelineModel`, `RustSdkMatrixClient` | memory | `eventRedacted` once per account generation, room and event, whether the room is open or closed; the open row is still rewritten only by the SDK's `eventChangedAt` diff and shares that one signal | a pagination/reset answer or reordered diff prepared before the redaction can re-show the old row; a late diff cannot emit a second signal | `tests/TimelineModelDiffTest.cpp`, `tests/NotificationProducerTest.cpp`, `tests/RedactionSignalTest.cpp` |
| Thread timeline | SDK thread timeline, mirrored per thread; `TimelineModel` | composite thread timeline id + event id | `TimelineModel`, `RustSdkMatrixClient` | memory | `eventRedacted` (real room id) and the thread diff `becameRedacted` | same as main; a thread page answer can repopulate the row | `tests/TimelineModelDiffTest.cpp`, `tests/NotificationProducerTest.cpp` |
| Event context view | SDK event context; `TimelineModel` context rows | real room id + event id | `TimelineModel`, `RustSdkMatrixClient` | memory | `eventRedacted` updates a loaded row; context diffs do not emit the semantic signal | a context page or event-source answer can keep the old body in view | `tests/ContextHandlersTest.cpp` covers reset/generation only |
| Reply and thread previews | `TimelineEvent::replyToPreview`, `threadLatestPreview`, and the loaded target row | (room id, target event id) | `TimelineModel` (`replyPreviewForEvent`) | memory | none of its own; a loaded redacted target is hidden, an unloaded target keeps the copied preview until a row update | a reply preview copied from the original payload survives when the target is outside the loaded window | `tests/TimelineModelDiffTest.cpp` reply-preview cases |
| Media browser | `mediaHistoryPage` answers | event id | `MediaHistoryModel` | memory | `eventRedacted` removes the matching rows; a bounded per-account redacted-id set rejects a late page | a page answer computed before the redaction cannot repopulate the row and its media keys | `tests/MediaHistoryModelTest.cpp` redaction cases |
| Local search results | Rust FTS index (`rust/src/localsearch.rs`) and `MessageSearchController::m_rows` | event id plus shown edit revision (`editId`) | `RustSdkMatrixClient` index, `MessageSearchController` | Rust account store; shown rows in memory | index tombstone (`forgetIndexedEvent`) and bounded `redacted` table (50,000 ids); `eventRedacted` drops the shown row by event or revision id | a search answer computed before the redaction cannot repopulate the row | `rust/src/localsearch.rs` redaction test; `tests/MessageSearchControllerTest.cpp` redaction cases |
| Server search results | homeserver search answers | event id, edit revision/target, and reply target | `MessageSearchController` | memory | `eventRedacted` drops the shown row by event id, `editId` or `replacesEventId`; a redacted reply target keeps the reply and strips its fallback quote; pending and late pages apply the same rule | an in-flight or late server page cannot show the old body | `tests/MessageSearchControllerTest.cpp` redaction cases |
| Saved items | account-data reference list (room/event/root ids); resolved previews | (room id, event id) | `SavedMessagesController` | account data persists ids only; previews in memory | `eventRedacted` clears preview/sender and marks unavailable; `m_redacted` blocks re-resolution | a resolve answer in flight is dropped by key and op generation | `tests/SavedMessagesControllerTest.cpp` |
| Activity | in-memory entries from sync/seed | account + event id | `ActivityModel` | memory | `eventRedacted` removes the row and any row pointing at it; 512-id bounded guard | a seed replay after the redaction is rejected by the redacted-id guard | `tests/ActivityModelTest.cpp` |
| Unified inbox | `UnifiedInboxModel::Entry` per account | account user id + event id (and `editId` for an edit) | `UnifiedInboxModel`; background accounts via `BackgroundSessionHost` | memory | `dropEvent(accountUserId, eventId)` is called for a background account; the model refuses the active account, so it has no row to drop | a later sync/backfill or a stale catch-up answer can re-add a background row, not an active-account one | `tests/UnifiedInboxModelTest.cpp` covers `dropEvent` and the active-account refusal |
| Desktop notifications | `NotificationManager` held and shown payloads | event id | `NotificationManager` | memory | `withdrawEvent(eventId)` from `AppController` and background hosts | a held undecryptable or queued notification must be withdrawn too; `withdrawEvent` covers both lists | `tests/NotificationProducerTest.cpp` |
| Voice playback and queue | `VoicePlaybackController` state; local index for findability | room id + event id | `VoicePlaybackController`, `AppController` | memory; index in Rust store | `eventRedacted` stops the active clip and removes it from the queue; the index forgets the event | a clip started from an older timeline row is re-checked on timeline changes and room switches | `tests/VoicePlaybackTest.cpp` |
| Image/video viewers | QML overlay entries or the active player | event id and media key for images, media key for video | QML `ImageViewerOverlay`, `VideoViewerOverlay`, `VideoPlayerCard` | memory and already-decoded media | `eventMediaInvalidated` removes the image entry and closes the image viewer when no entries remain, closes the video viewer, and resets a video card's playback | a viewer opened after the first invalidation but holding already-decoded bytes can still show them until closed or re-invalidated | `tests/MediaViewerNavigationQmlTest.cpp` covers the image viewer; `tests/qml/tst_VideoPlayer.qml` covers the card |
| In-memory media | `MediaBridge` decoded and playable caches | cache key (media key + kind/edge) | `MediaBridge` | memory and staged cache files | `eventRedacted` → `MediaBridge::invalidateEvent` (wired by `AppController`): only the event's media keys are dropped, and an in-flight completion for a dropped key is discarded | a late completion cannot publish the bytes again; another event sharing the MXC keeps its own | `tests/MediaBridgeTest.cpp` `invalidateEvent*` cases |
| Disposable caches | mock/HTTP `CacheStore` (`events` table) and Rust media store | event id and media keys | `CacheStore` (`markEventRedacted`), Rust media store | app-owned SQLite for the mock backend; SDK cache for the Rust backend | the mock tombstone clears `body`, reply preview, media fields and reactions and `updateEvent` refuses to overwrite it; for the Rust backend `MediaBridge::invalidateEvent` releases the event's media lookup keys (`forget_event_media`) without evicting SDK-cached payloads, which may be pinned or shared | a stale update or replay cannot restore the mock row; failed scratch removals are retried by `MediaBridge` | `tests/CacheStoreSecurityTest.cpp`, `tests/MediaBridgeTest.cpp` |
| Local-AI derived results | not present in this tree; `AiController::invalidateEvent` is owned by lai-2 | event id | lai-2 | not present | none until lai-2 lands: its event invalidation must be called from the same redaction signal | a summary/OCR/transcript derived from a redacted event must be purged by its source reference | none in this tree |
| Private exports | user-written room export / saved media file | not tracked | user file | outside app storage | none by design | an exported copy is not recalled; document it as out of scope | `tests/RoomExportTest.cpp` covers export only |

## Kept-media clear failures

`rooms::clear_kept_media` counts the kept files it removed and the ones the OS
refused to remove. Any refused file makes the outcome `clean_failed`, so the
Settings action reports a failed clear instead of a success and can be run
again; the count of what was already removed is kept.

## Live verification (2026-12-01)

Flatpak `lightning_0.10.7+git20261201.f0f392f_amd64`, source `f0f392f5`,
Qt 6.11.3, GStreamer 1.26.11, org.kde.Platform 6.11, package pipeline
3139157793 (build job 18539309134). Disposable accounts on a local Continuwuity
(`127.0.0.1:18008`); redactions were sent by Element Web 1.12.24 in a private
headless Chromium. Synthetic content only; evidence in
`/mnt/storage/scratch/oc-live/rel-28/evidence/`.

| Projection | Live verdict | Evidence |
|---|---|---|
| Main room timeline | PASS | A text and an encrypted image showed "Message deleted" live; the redacted rows stayed gone after closing and reopening the room and after restarting the app. |
| Thread timeline | NOT TESTED | No thread was opened; the thread diff shares the main timeline model path. |
| Event context view | NOT TESTED | No permalink/context jump was opened. |
| Reply and thread previews | PASS | The reply preview changed from the original body to "Original message removed" while the reply body remained. |
| Media browser | PASS | With the Media tab open, the encrypted image was the only tile; it disappeared live ("0 media items", "Nothing of this kind"). |
| Local search results | PASS | An indexed result was open; redaction removed it live and the dialog showed "No matches in indexed messages". |
| Server search results | PASS | A server result was open; redaction removed it live and the dialog showed "No messages found". |
| Saved items | PASS | A saved row open in Saved messages changed live to "Message unavailable or redacted". |
| Activity | NOT TESTED | Only one foreground account; no activity entries were produced. |
| Unified inbox | NOT TESTED | No background-account row existed. |
| Desktop notifications | PASS | A private dunst server showed the notification; redaction logged "withdrew a notification for a removed message". |
| Voice playback and queue | PASS | A playing voice message and its docked mini player disappeared when the event was redacted. |
| Image/video viewers | NOT TESTED | Neither viewer was open during the live redactions. |
| In-memory media | PASS | Redaction logged `media invalidated keys=1 blobs=0 cached=1`; the media-browser tile did not reappear. |
| Disposable caches | NOT TESTED | The live run used the Rust backend; the mock/HTTP `CacheStore` and SDK media-cache eviction were not exercised. |
| Local-AI derived results | NOT TESTED | The feature is not present in this tree. |
| Private exports | NOT TESTED | No Save As export was made; it remains outside automatic cleanup. |

No live FAIL. Remaining gaps, each already covered by the table above:

- Image viewer removal and active video playback still need live checks with
  the viewers open. Owner REL-D04/c13-6.
- Activity and unified-inbox live coverage needs a background account: owner
  APP-02/c13-6.
- Thread and event-context live cases need those views open: owner REL-D03/D05.
- A mock-backend run should check `CacheStore` row scrubbing. A Rust-backend
  run should verify disk media eviction. Owner REL-D04.
- Local-AI invalidation remains owned by lai-2 and must call the same signal.
- Private exports stay out of scope by design.
