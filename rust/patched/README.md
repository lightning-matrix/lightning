`matrix-sdk-0.18.0-lightning/` is the crates.io `matrix-sdk` 0.18.0 package with
upstream commit 83e14bf13 ("The EventCache receives RoomUpdates from the sync
flow") backported: sync hands room updates to the event cache directly, so a
lagging listener can no longer clear every room's cached history.

Three local changes, not upstream. First ("known page after its gap"): in
`event_cache/caches/room/pagination.rs` a back-paginated page is dropped, and
its gap resolved, when every event in it is already stored after the gap being
filled, whoever sent them. Upstream keeps such a page when all of it is our
own and moves the events to the gap, which misorders the room when an older
gap is filled after a newer one already covered it. Events stored before the
gap, as the send queue's are, keep upstream's behaviour. Second:
`RoomEventCache::network_back_pagination_count()` exposes a per-cache count of
`/messages` requests so the host's opt-in pagination trace can tell a network
page that inserted nothing from a local start. Third:
`SendHandle::abort_if_unsent` aborts an in-flight event request itself —
dropping its HTTP future and removing it from the store — instead of
scheduling a dependent redaction, and reports whether it removed a queued
request or aborted an in-flight one; the sending task emits
`CancelledLocalEvent` once the dropped future settles, or `SentEvent` if
the response arrived first.

`matrix-sdk-crypto-0.18.0-lightning/` is the crates.io `matrix-sdk-crypto`
0.18.0 package with one local change: when a MatrixRTC call media key is refused
because its sender device does not meet the trust requirement, the crypto layer
reports the authenticated room, sender and device to a receipt hook the app
registers, without exposing the key. Upstream drops the event before any handler
can see its type or room. `rust/src/rtc.rs` turns a receipt for the live call
registration into that call's media-block warning and never installs a refused
key. No cryptography changes.

Remove the local changes and both `[patch.crates-io]` entries in
`rust/Cargo.toml` when a matrix-sdk release includes the commit, the pagination
change, the event-send abort and the call-key receipt hook.

MSC4354 sticky events / the MSC4480 sliding-sync extension are NOT patched
here. The 0.18 path has no receive or send seam; the supported implementation
first ships in matrix-sdk 0.20.0. See `docs/matrixrtc-sdk-adapter.md`.
