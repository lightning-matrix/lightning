# MatrixRTC sticky-event SDK adapter

Decision record for PJ-RTC-04. It fixes the SDK seam that PJ-RTC-11 must use
before any stable MatrixRTC membership is sent or trusted. No SDK source is
patched by this record.

## Decision

Lightning's pinned matrix-sdk 0.18.0 has **no supported seam** for MSC4354
sticky events. The supported implementation exists upstream in matrix-sdk
0.20.0. Stable encrypted MatrixRTC membership is therefore **blocked on a
reviewed SDK upgrade to matrix-sdk 0.20.0 or later**; 0.18 is not downported.

* Receive: do not add a sticky path to 0.18. `Room::sticky_events`,
  `StickyEvents`, `StickyEvent` and `Client::supports_sticky_events` do not
  exist, and the typed sync response cannot carry the MSC4480 extension.
* Send: do not add a sticky path to 0.18. `Room::send_raw` has no
  `with_sticky_duration`, and ruma 0.24's send request has no
  `sticky_duration_ms` field.
* Until the upgrade lands, Lightning keeps publishing and reading only the
  legacy `org.matrix.msc3401.call.member` state event. It must not advertise
  stable membership, must not emit `m.rtc.member`, and must not attempt to
  decrypt or key-share from sticky membership.
* The 0.18 parser in `rust/src/rtc.rs` and the store in `rust/src/sticky.rs`
  stay as tested input validation; they are fed by no production path.

This is a dependency decision, not a new product decision: MSC4354/MSC4480 and
the SDK entry points below are the reviewed protocol.

## Pinned graph (rust/Cargo.lock at this branch)

| Crate | Version | Source / checksum |
|---|---|---|
| matrix-client-rust | 0.10.7 | workspace |
| matrix-sdk | 0.18.0 | path `rust/patched/matrix-sdk-0.18.0-lightning` |
| matrix-sdk-base | 0.18.0 | registry `e09a917eb1f7643d9d9a06b2f131e2ceb39df6910a7b830dac18bfd6db37a1f5` |
| matrix-sdk-common | 0.18.0 | registry `2b9d1e0fee0f090180ef9457034adc547e80de9e6e3eb2e63aaac68a8476f836` |
| matrix-sdk-ui | 0.18.0 | registry `6d1f2b8a8cf57164d7cee4eb61c0b9f074b2e11d766a9391b7db0b9f2cbd83d8` |
| ruma | 0.16.0 | registry `ee4fe5bfacdb0e95e733da3b6c37d98edf46447a4a8e8dea824e0da266d8ad59` |
| ruma-client-api | 0.24.0 | registry `bf7ca43a888ca569168d7e3901f4dd14a777b860bb19f4c08e35414162eb261c` |
| ruma-events | 0.34.0 | registry `85d2f90830fc131691349b96a69ff53444eb6c3e8dc7869c77961b43cfaf3344` |
| ruma-common | 0.19.0 | registry `2c3b4f00112791b490acce57df1ce3eb3f88899b045bebcff8a29f75369640cc` |

The vendored matrix-sdk is crates.io 0.18.0 plus upstream commit
`83e14bf13` and the local "known page after its gap" pagination change
(`rust/patched/README.md`). It does not carry MSC4354.

Reference implementation: matrix-rust-sdk commit
`2997e7c7ba05d1d154c957fb5a6ef2ce5b17fce3` (2026-09-09, "feat(sticky events):
add MSC4354 sticky events over the MSC4480 sliding sync extension"), first
released in `matrix-sdk-0.20.0` (tag object `12c29ad1b5d9aec29fc2987f9311d20881c4e7b2`,
tag commit `bc1c5da3fbd63c4e9eaa8679bb60c36a8ec58c3b`, 2026-11-25). At that tag:

* matrix-sdk / matrix-sdk-base / matrix-sdk-ui / matrix-sdk-common /
  matrix-sdk-crypto are 0.20.0.
* ruma 0.18.0, ruma-client-api 0.26.0, ruma-events 0.36.0, ruma-common 0.21.0.
* Feature chain: `matrix-sdk-ui/unstable-msc4354` ->
  `matrix-sdk/unstable-msc4354` -> `matrix-sdk-base/unstable-msc4354` ->
  `ruma/unstable-msc4480`.

## Why 0.18 has no seam

`matrix-sdk` 0.18.0:

* `sliding_sync/builder.rs` exposes only `to_device`, `e2ee`, `account_data`,
  `typing`, `receipts` and `thread_subscriptions`; `with_all_extensions` sets
  those and nothing else.
* `sliding_sync/mod.rs` clones the typed `http::request::Extensions` into each
  request and reads only the known fields of `http::response::Extensions`.
* `sliding_sync/client.rs` calls `Client::send(request)` with the ruma v5
  request/response type; there is no raw-body hook.

ruma-client-api 0.24.0:

* `sync_events::v5::request::Extensions` has known fields plus a **private**
  `#[serde(flatten)] other`; a crate outside ruma cannot add or observe the
  MSC4480 extension.
* `sync_events::v5::response::Extensions` has known fields only. Serde drops
  `org.matrix.msc4354.sticky_events` without an error, so the extension never
  reaches `matrix_sdk_base`.
* `message::send_message_event::v3::Request` has no `sticky_duration_ms` query
  field; `delayed_events::delayed_message_event::unstable::Request` has no
  equivalent body field either.

matrix-sdk-base 0.18.0:

* `process_sliding_sync` walks `response.rooms` and the known extension
  fields; it has no sticky module, no pending-decryption lane, no per-room
  sticky map and no room-key retry hook for such events.

matrix-sdk-ui 0.18.0:

* `RoomListService::new_with` constructs its own `SlidingSync` and enables a
  fixed extension set. There is no `unstable-msc4354` feature and no way for
  the application to add an extension to that instance.

What 0.18 does provide, and what the receiver would reuse: the single
`SyncService` sliding-sync loop, and the normal SDK decryption call
`Room::decrypt_event(&Raw<OriginalSyncRoomEncryptedEvent>, _) -> TimelineEvent`.
`TimelineEvent::encryption_info()` yields `EncryptionInfo { sender,
sender_device, verification_state, ... }`. That is the device authority; event
content claims are not.

## Supported seam (matrix-sdk 0.20.0)

### Receive

| Symbol | Use |
|---|---|
| `matrix_sdk::sliding_sync::SlidingSyncBuilder::with_sticky_events_extension` | enables `org.matrix.msc4354.sticky_events`; `with_all_extensions` enables it by default when the feature is on |
| `matrix_sdk_ui::room_list_service::RoomListService` (feature `unstable-msc4354`) | enables the extension on the room-list sliding sync |
| `matrix_sdk::Room::sticky_events() -> StickyEvents` | per-room, memory-only map |
| `StickyEvents::{live, unexpired, subscribe}` | snapshot and live updates; pending decryption is internal to the SDK |
| `StickyEventsUpdate { added, updated, removed }` | one batch per sync response or expiry pass |
| `StickyEvent::{key, event_id, kind, raw, encryption_info, expires_at}` | event identity, decrypted kind and device metadata |
| `StickyKey { sender, event_type, sticky_key }` / `RemovalReason::{Expired, Replaced, RoomLeft}` | map identity and removal cause |

The map is keyed by `(room_id, sender, type, content.sticky_key)`, ordered by
`origin_server_ts + sticky.duration_ms` then event ID, expires entries against
`unsigned.msc4354_sticky_duration_ttl_ms`, keeps encrypted events that cannot
be decrypted yet, and retries them from the room-key stream. It is not
persisted: a restart or a new sliding-sync position re-delivers every live
event.

### Send

| Symbol | Use |
|---|---|
| `matrix_sdk::Client::supports_sticky_events()` | `/versions` feature `org.matrix.msc4354` |
| `Room::send_raw(..).with_sticky_duration(Duration)` | encrypts through the normal room-encryption path, then sends `sticky_duration_ms` |
| `Room::send(..).with_sticky_duration(Duration)` | same for typed content |
| `ruma_client_api::message::send_message_event::v3::Request::sticky_duration_ms` | wire field `org.matrix.msc4354.sticky_duration_ms`, clamped by ruma to 1 hour |

The duration is a query/body parameter only. The server treats an unknown
parameter as a normal event; the client must check `supports_sticky_events`
before choosing the stable lane.

## Adapter contract (PJ-RTC-11 and dependents)

1. **One sync loop.** Use the existing `SyncService`/`RoomListService`; never
   open a second sliding sync, never issue a raw `/sync`, and never write the
   SDK state or event-cache databases.
2. **Account and generation scope.** For every `StickyEventsUpdate`, capture
   the account generation and room before awaiting. Drop the update if the
   account, generation, call lane or room left changed; call
   `StickyStore::retire`/`retire_room` on logout and room leave.
3. **Device authentication.** For encrypted events, `StickyEvent::raw()` is
   the decrypted form and `encryption_info()` is `Some` only after SDK
   decryption. Accept `sender_device` only when `info.sender` equals the
   envelope sender; otherwise pass `authenticated = None` and mark the member
   ineligible for media-key distribution. Never trust `content.device_id`,
   `member.user_id` or `content.user_id`.
4. **TTL.** Feed the store the server-relative remaining lifetime, not a local
   absolute deadline. If the adapter translates 0.20's
   `StickyEvent::expires_at`, compute `remaining_ms = expires_at - now` at
   handoff, clamp to `0..=3_600_000`, and keep the receipt monotonic instant
   so a late decryption cannot extend the entry. Missing or non-positive TTL
   is not joined.
5. **Late decryption.** Rely on the 0.20 pending lane (fed by the SDK's
   room-key stream) or the existing
   `StickyStore::remember_candidate`/`resolve_candidate` pair when the bridge
   feeds the store itself. Do not implement Megolm or Olm; do not request room
   keys with a custom event. The SDK's room-key stream is the only retry
   source.
6. **Redaction, leave and expiry.** A `removed` entry with `RoomLeft` retires
   the room; an explicit redaction (available through the room event stream)
   calls `StickyStore::redact`; `Expired` is already the store's own deadline
   and must not be extended. A replaced tombstone removes the key and blocks
   older arrivals.
7. **No plaintext or key exposure.** No content, key material or ciphertext is
   logged or persisted. The store is memory-only. The bridge emits account,
   room, sender, authenticated device, event ID and remaining TTL only.

## Fixtures and acceptance probe

These are the request/response shapes from the ruma-client-api 0.26.0 types
used by matrix-sdk 0.20.0, and the assertions the later isolated fixture must
run on that dependency. The current card is documentation-only and the 0.18
dependency remains blocked, so nothing here is an executed result.

The sliding sync position and poll timeout are query parameters, not body
fields (`#[ruma_api(query)]` on `Request::pos` and `Request::timeout`; the
timeout is encoded in milliseconds). A resumed request is therefore:

```http
POST /_matrix/client/unstable/org.matrix.simplified_msc3575/sync?pos=s1&timeout=30000
```

with the body (`Request::{conn_id,txn_id,lists,room_subscriptions,extensions}`;
`set_presence` is omitted at its default):

```json
{
  "conn_id": "room-list",
  "lists": {
    "room-list": {
      "ranges": [[0, 19]],
      "timeline_limit": 1
    }
  },
  "extensions": {
    "org.matrix.msc4354.sticky_events": {
      "enabled": true
    }
  }
}
```

`request::StickyEvents` in 0.26.0 has only `enabled`, `limit`, `lists` and
`rooms`; it has no continuation token, and `response::StickyEvents` has no
`next_batch`. Omitting `lists` and `rooms` enables the extension for all lists,
which is what `RoomListService` does. The position token (`Request::pos` and
`Response::pos`) is the only resume point.

Response extension with one encrypted membership:

```json
{
  "pos": "s2",
  "extensions": {
    "org.matrix.msc4354.sticky_events": {
      "rooms": {
        "!call:example.test": {
          "events": [
            {
              "type": "m.room.encrypted",
              "event_id": "$sticky-member",
              "sender": "@alice:example.test",
              "origin_server_ts": 1757920344000,
              "msc4354_sticky": { "duration_ms": 600000 },
              "unsigned": { "msc4354_sticky_duration_ttl_ms": 540000 },
              "content": {
                "algorithm": "m.megolm.v1.aes-sha2",
                "ciphertext": "<Megolm ciphertext>",
                "device_id": "ALICE1",
                "sender_key": "<Curve25519 identity key>",
                "session_id": "<Megolm session id>"
              }
            }
          ]
        }
      }
    }
  }
}
```

The later isolated fixture must prove typed serialization and deserialization
through these exact 0.26.0 types, normal SDK decryption/encryption (no custom
crypto), and position/reconnect behavior: an initial request with `pos: None`
receives the live set, a resumed request carries the previous `Response::pos`,
and a session restart without `pos` receives the still-live set again without
creating duplicates.

Decrypted content that the SDK must yield (the event type is carried inside the
ciphertext; the envelope above is `m.room.encrypted`):

```json
{
  "type": "m.rtc.member",
  "content": {
    "sticky_key": "ALICE1",
    "slot_id": "m.call#room",
    "member": { "id": "ALICE1", "membership": "join" },
    "application": { "type": "m.call", "intent": "m.audio" }
  }
}
```

The probe must assert, from the same response through the real sync/decrypt
path:

1. The event reaches the adapter with `event_id = "$sticky-member"`,
   `sender = "@alice:example.test"`, `sender_device = "ALICE1"` and
   `remaining_ms = 540000` at receipt (not `origin_server_ts + duration`).
2. A response whose `EncryptionInfo.sender` differs from the envelope sender,
   or whose `sender_device` is absent, yields `authenticated = None` and
   `eligible_for_key_distribution() == false`.
3. A redacted event, a `leave` event, a room leave and expiry each remove the
   member; a duplicate delivered through both timeline and extension never
   creates two members.
4. An event without a key is pending and does not enter the visible map; after
   the room key is delivered it resolves with the TTL measured from the
   original receipt, not from decryption.
5. A response without the extension leaves the existing map unchanged and
   still processes rooms normally.
6. After account retirement, an update carrying the retired generation
   returns no member (`StickyIngest::Retired`).

Existing anchors that already cover input validation and retirement:
`rust/src/sticky.rs::account_switch_rejects_the_previous_generation`,
`tombstone_capacity_overflow_is_incomplete`, `candidate_capacity_overflow_is_incomplete`,
`ordering_is_intended_expiry_then_event_id`, and
`rust/src/rtc.rs::key_eligibility_requires_known_encryption_metadata`.

## Rejected alternatives

**Downport the upstream sticky module into matrix-sdk 0.18.** The upstream
commit adds ~1,800 lines in `matrix-sdk-base/src/sticky`, ~220 lines in
`matrix-sdk-base/src/sliding_sync.rs`, ~170 lines in the MSC4186 extension
processor, the room accessor and task, plus the ruma wire types and the
matrix-sdk/matrix-sdk-ui feature plumbing. Lightning vendors only the
matrix-sdk facade; matrix-sdk-base, matrix-sdk-ui, ruma-client-api and
ruma-events are registry crates. The downport would therefore add path patches
for at least `matrix-sdk-base`, `ruma-client-api` and `ruma-events`, and copy
the base response processor and pending redecryptor into the tree, then be
discarded at the 0.20 upgrade. That is not the narrow vendor patch the calls
spec asks for, and it moves crypto-adjacent response handling into an
unreviewed copy.

**Raw wire shim inside `matrix-sdk/src/sliding_sync`.** A wrapper request could
re-serialize the v5 body to add the extension and a wrapper response could
parse the same body as raw JSON, then call `Room::decrypt_event`. It stays on
the single sync loop and is technically possible inside PJ-RTC-11's file
ownership. It is rejected because it duplicates the base response processor,
does not cover send, is not the supported upstream API, and would need its
own retry/lifetime review. Reconsider only if the 0.20 upgrade is rejected for
a non-technical reason, as a separately reviewed fallback.

**Second `/sync` client, custom decryption, or direct SDK database writes.**
Prohibited by the execution contract and the calls spec; no evidence is
needed beyond that.

## Packaging consequences

None in this record: `rust/Cargo.lock`, `cargo-sources.json`, the Flatpak
manifest and `packaging-ci/` are unchanged. `rust/patched/README.md` only gains
the note that MSC4354/MSC4480 is not patched into the 0.18 vendor.

For the approved 0.20 upgrade:

* Move matrix-sdk, matrix-sdk-base, matrix-sdk-common, matrix-sdk-crypto and
  matrix-sdk-ui to 0.20.0, and ruma/ruma-* to the 0.20.0 lock versions.
* Regenerate `cargo-sources.json` with `scripts/update-cargo-sources.sh`;
  `packaging-ci/tests/test-cargo-sources-lock.py` fails until it matches the
  new lock.
* Enable `unstable-msc4354` in `matrix-sdk-ui` (its chain reaches
  `ruma/unstable-msc4480`); do not enable it on a crate the app does not link.
* Rebase or drop `rust/patched/matrix-sdk-0.18.0-lightning`: update
  `rust/patched/README.md`, `rust/Cargo.toml`'s `[patch.crates-io]` entry and
  the version-specific reasons in `packaging-ci/advisories/triage.toml`.
* Re-run the Flathub offline build path; a new registry version must appear in
  the regenerated `cargo-sources.json`, while path crates do not.

For a rejected 0.18 downport the lock would gain path entries for
`matrix-sdk-base` and the ruma crates, which are currently registry crates in
`cargo-sources.json`; the vendor list, advisory triage and offline build would
all need a separate reviewed change.

## Follow-ups

* A dependency card owns the SDK 0.18 -> 0.20 upgrade and its full test/packaging
  evidence.
* PJ-RTC-11 implements the receive adapter against the approved 0.20 symbols
  above, not against 0.18. It must not claim stable support while the adapter
  is absent.
* PJ-RTC-09/stable writer and any trusted-device handoff remain blocked until
  both receive and send symbols exist and the bridge proves device
  authentication.
* Legacy MatrixRTC and legacy 1:1 calls continue unchanged.
