`matrix-sdk-0.18.0-lightning/` is the crates.io `matrix-sdk` 0.18.0 package with
upstream commit 83e14bf13 ("The EventCache receives RoomUpdates from the sync
flow") backported: sync hands room updates to the event cache directly, so a
lagging listener can no longer clear every room's cached history.

One local change, not upstream ("known page after its gap"): in
`event_cache/caches/room/pagination.rs` a back-paginated page is dropped, and
its gap resolved, when every event in it is already stored after the gap being
filled, whoever sent them. Upstream keeps such a page when all of it is our
own and moves the events to the gap, which misorders the room when an older
gap is filled after a newer one already covered it. Events stored before the
gap, as the send queue's are, keep upstream's behaviour.

A second local change exposes the SDK's existing typed to-device decryption
outcome (`ToDeviceUnableToDecryptReason`) as an event-handler context. It does
not change crypto behavior; `rust/src/rtc.rs` uses it to separate an
authoritative `UnverifiedSenderDevice` refusal from an ambiguous Olm failure.

Remove both, and the `[patch.crates-io]` entry in `rust/Cargo.toml`, when a
matrix-sdk release includes that commit, the pagination change and the typed
to-device outcome.
