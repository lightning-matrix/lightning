# Resource policy: optional-work admission

This document records the expense producers that run beside protocol traffic,
classifies them, and defines `src/app/ResourcePolicy.h`. A consumer applies it
to its existing queue rather than adding a second one.

## Classification

Nothing in the policy applies to **critical protocol work**: sync and Sliding
Sync, E2EE key delivery and crypto, send acknowledgements, call audio/video,
and cancellation or cleanup paths. A consumer may only consult the policy
before admitting an *optional* unit; it must never wait on it inside a
protocol callback or on the GUI thread.

- **Interactive**: work the user just asked for, and what they can see now —
  visible media fetches, Save As, a user-started image/folder send, room export
  the user opened, explicitly enabled live captions or dictation. It is bounded
  by the same ceilings but must not be deferred because of a call or scroll.
- **Deferrable**: prefetch and speculative fetches, whole-history indexing,
  poster extraction, off-screen preparation, batch OCR/transcription and model
  downloads. This is what the policy reduces first.

## Producer inventory

| Producer | Admission point | Maximum concurrency | Cancellation | Unit of work | Progress |
|---|---|---|---|---|---|
| MediaBridge fetch/prefetch | `MediaBridge::pump` over `m_queue` + `m_inflight` | 8 total, 6 with priority >= 2; 15 s starvation promotion | `abortFetch`, `cancelPrefetch`, `cancelPlayable`, `cancelSave` | one media object or thumbnail | `healthSnapshot()`: inflight, queued, oldestInflightMs, completed, failed, timedOut, cancelled, cache hit/miss |
| Full-history indexing | `rust/src/indexall.rs` single drive loop; holds set through `setIndexAllHold` | one pass; one room at a time; 10 s room gap, 5 s page gap, 500 ms hold poll | pause, cancel, per-account stop | one room (paged scan) | `Status` (state, position, written, failed rooms, retry) |
| Video posters | `VideoPosterExtractor` worker thread | one active, FIFO queue | `cancel(tag)` drops queued or stops the active job (6 s timeout) | one video decode + JPEG encode | `healthSnapshot().wantedPosters` |
| Image send prep | `AttachmentQueueModel` on `QThreadPool::globalInstance()` | default pool thread count; one job per image >= 1 MiB | `std::atomic<bool>` checked before the copy | one image read/strip/write | deferred entry state, no byte progress |
| Folder archive | `AttachmentQueueModel` on the global thread pool | one scan and one archive job at a time | shared atomic flag checked per entry | one folder scan or zip write (256 entries, 8 levels, 16 MiB review caps) | `folderReviewed`, `archiveCreated` |
| Room export | `mx_rust_room_export_start` task on the SDK runtime | one task per export op, 100-event pages | `mx_rust_room_export_cancel` aborts the task; session lifecycle also stops it | one page of 100 events | `room_export_page`: rows/scanned totals, stop reason |
| Thumbnails | same MediaBridge queue (priority 1/2); decode in `MediaImageProvider` | part of the 8/6 ceilings; decode is bounded to 4096 px on the GUI thread | follows the media key's interest sets | one thumbnail decode | `stalltrace` category `image-decode` |
| Local AI (`lai-*`) | separate runtime process per engine, one `run` at a time | one job per engine process | `cancel` frame, then kill; per-capability watchdog | one explicit document, image, utterance or message | frame-level result and job state |

Timing evidence comes from `GuiStallTracer` (`stalltrace::noteGuiWork`,
`Scope`) and the MediaBridge counters above. No new timer is needed for the
producers listed here.

## Policy contract

`lightning::ResourcePolicy` is a `QObject` with no Qt GUI dependency. State
changes are immediate; the `changed()` signal is coalesced by a single-shot
timer whose delay is injectable for tests (default 40 ms). A change that
returns to the last emitted limits before the timer fires emits nothing.

Inputs:

| Input | Default | Effect |
|---|---|---|
| `windowActive` | true | gates `interacting`; an inactive window cannot be scrolled by the user |
| `windowHidden` | false | stops speculative fetches and suppresses `interacting` |
| `callActive` | false | call hold |
| `interacting` | false | scroll/resize hold, only while the window is active and visible |
| `lowResourceMode` | false | user/administrator choice; no settings UI yet |
| `explicitUserWork` | false | lifts admission ceilings and preparation permits while a user-requested job is pending |

Hold reasons are independent bits (`HoldCall`, `HoldInteraction`,
`HoldLowResource`); clearing one never clears another.

Outputs (idle defaults reproduce today's values):

| Output | Idle | Call | Interaction | Low resource |
|---|---|---|---|---|
| `mediaMaxConcurrent()` | 8 (`MediaBridge::kMaxConcurrent`) | 6 | 7 | 4 |
| `mediaMaxHeavyConcurrent()` | 6 (`MediaBridge::kMaxHeavyConcurrent`) | 4 | 5 | 2 |
| `prefetchAllowed()` | true | false | false | false |
| `optionalPrepPermits()` | 1 | 0 | 0 | 0 |
| `indexHoldBits()` | 0 | `IndexAllHoldCall` | `IndexAllHoldScroll` | 0 |

Overlapping holds take the lower ceiling. `windowHidden` leaves the ceilings
alone and only refuses speculative fetches. `explicitUserWork` restores the
idle ceilings and permits so a user-requested save or send is not deferred;
it does not re-enable prefetch or clear the indexing holds.

A consumer must combine the ceilings with `prefetchAllowed()` so speculative
work is refused before an interactive request queues behind it. MediaBridge's
existing priority and starvation rules stay authoritative on top of the
ceilings. `MediaBridge::setAdmissionLimits` takes the three media outputs;
while speculative prefetch or a speculative animated probe is held it stays
queued. Chrome and speculative work are admitted only up to one slot below
the total and heavy ceilings, so visible media, user saves and a direct viewer
activation can still dispatch. A direct demand promotes the existing queued
probe instead of starting a second request. When a policy change lowers a
ceiling below the optional work already in flight, the bridge cancels the
highest-class optional requests until the reserved interactive slot fits;
materialized images, saves, playback and explicit probes are not cancelled.
Automatic video-poster fetches wait with speculative work, while a playback
demand promotes the shared source.
`AppController` owns one policy and maps `indexHoldBits()` onto the existing
`MatrixClient::IndexAllHoldCall` / `IndexAllHoldScroll` bits; a call or scroll
transition changes the backend hold once.

Window active/hidden and call/scroll interaction are fed from the existing
`AppController` window-state and timeline-scroll signals. Account changes keep
using the existing `MediaBridge` session lifecycle, which drops queued
optional work.

## Local AI contract

The `lai-*` runtime is a separate process per engine with one run at a time,
lowered CPU priority, cancellation by frame and a per-capability watchdog. It
starts only from an explicit per-item user action and never from receipt,
playback or a media callback. Those jobs are interactive and are not held
during a call. Batch OCR/transcription, model downloads and speculative
inference, if added later, are deferrable and must consult
`optionalPrepPermits()`/`prefetchAllowed()` instead of starting another
process per item.

## Measurement

`resource-workload` (ctest, offscreen, deterministic single-thread pool) runs
the same script twice: 12 optional previews and one user Save As with no hold,
then with the interaction or call hold. The assertions are ordering and counts,
not wall-clock targets. The save is admitted while optional work is held, every
preview completes after the hold ends, rapid window/focus toggles keep the
permit limit equal to `optionalPrepPermits()`, and destroying the policy
invalidates outstanding permits with no queued dispatch afterwards. The trace
counter test checks requests/queued/completed and the GUI stall counters without
any ms bound. Offscreen timings from this test are not hardware evidence.

Set `LIGHTNING_RESOURCE_TRACE=1` for a counted summary every 10 s and at policy
shutdown in the `lightning.resourcetrace` category: optional requests, queued and
completed, last/max queue latency in ms, plus `GuiStallTracer` stall count and
last stall duration. Resource tracing enables the stall collector automatically;
`LIGHTNING_GUI_STALL_TRACE` additionally enables per-stall warnings. Queue latency
includes time waiting for the owner thread to dispatch an admitted callback.
The summary contains counts and durations only, no keys, paths or ids.

Not measured here: responsiveness on real hardware while resizing or scrolling
during a real call, thousands of warm-cache previews, and real network latency
for previews or Save As. Those need a fixed machine and a before/after run.
Current evidence does not require a shared process-wide scheduler; that remains
TBD.
