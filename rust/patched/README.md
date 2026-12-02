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

`matrix-sdk-crypto-0.18.0-lightning/` is the crates.io `matrix-sdk-crypto`
0.18.0 package with one local change: its to-device trust filter also decrypts
`io.element.call.encryption_keys` from an unverified sender, which upstream
refuses before the handler sees the event type or room. `rust/src/rtc.rs`
applies the same `TrustRequirement` afterwards, never installs a refused key,
and reports the refusal only for the live call's room. The SDK already
decrypted the event to classify it; no cryptography changes.

Remove the local changes and both `[patch.crates-io]` entries in
`rust/Cargo.toml` when a matrix-sdk release includes the commit, the pagination
change and the call-key trust hook.
