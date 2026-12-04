# Call handoff v1

Status: **frozen for Opus review.** PJ-HO-05 may not implement the state machine
until this protocol and its test oracles are reviewed. D18 is approved; this
document is the technical contract, not another product decision.

Handoff moves microphone and camera intent for one encrypted MatrixRTC call
between two devices of the same Matrix account. It never moves screen share,
caption text, an access token, an SFU JWT, an Olm session or a media key. The
target obtains its own membership, keys and authorization through the normal
call paths.

## Decision record

| Item | Value |
|---|---|
| Choice | SDK Olm-encrypted to-device `org.lightning.call.handoff` v1 between the account owner's cross-signed devices, with a measured publishing fence and no media-key or JWT transfer |
| Rejected alternative: plaintext or room event | Room events expose control metadata to every room member and cannot authenticate one endpoint device |
| Rejected alternative: custom cryptography | CLAUDE.md section 6 and D18 forbid custom Matrix cryptography; the SDK Olm to-device lane already has replay protection |
| Rejected alternative: transfer a media key or SFU JWT | D18 forbids it; the target gets its own membership, keys and authorization through normal paths |
| Rejected alternative: generic isDeviceVerified or the display trusted flag | isDeviceVerified is a constant false stub and trusted is a display fact; neither is owner cross-signing |
| Rejected alternative: AllDevices fan-out | The existing media-key send uses CollectStrategy::AllDevices; handoff must address exactly one target device |
| Rejected alternative: automatic source resume after ambiguous ready | A partition could leave two automatic transmitters |
| Rejected alternative: legacy 1:1 peer-call handoff | Legacy peer calls have no authenticated member instance and stay outside handoff v1 |
| Matrix SDK | matrix-sdk 0.18.0 |
| Matrix SDK UI | matrix-sdk-ui =0.18.0 |
| Matrix SDK base | matrix-sdk-base =0.18.0 |
| Dependency branches | oc-pj-ho-01 271da705b2f4b9c3fc2dcf48119301152dcf342a; oc-pj-ho-03 e6772efdf29f22da90377c8a8badfb350f0aa01f |
| Public baseline | 28dcd3ae3854988b5c406529ed2a1ecd156a19f5 |
| Review gate | Opus reviews this protocol and its test oracles before PJ-HO-05 dispatches |

## Executor baseline

- `RtcSession.h` defines `RtcMembershipHandle` with `protocol`, `memberId` and
  `joinedAtMs`; legacy `legacy3401` handles need the join timestamp because a
  rejoin reuses the membership ID, stable `stable4143` handles do not.
  `RtcParticipant` carries `ownUser`, `ownDevice`, `authenticated` and
  `encrypted`, and PJ-HO-01 adds `protocolMemberId`.
- `RtcController::ownOtherDeviceCandidates(roomId)` returns protocol-qualified
  own-other-device instances. Its `trusted` field is fail-closed until
  `RtcController::setDeviceTrustResolver` is wired to
  `CryptoManager::isOwnDeviceHandoffEligible`.
- `CryptoManager::isOwnDeviceHandoffEligible` accepts only a device with
  `hasCryptoIdentity` and `crossSigned` from the latest armed SDK device-list
  answer. `isDeviceVerified` stays a constant false stub and is never
  authorization.
- `SfuCallController::join` and `teardown` are generation-guarded, and a
  membership publish that lands after leave is retracted. `SfuMediaEngine`
  exposes outgoing frame counters and `stop()` waits for bounded publish
  teardowns, but there is no handoff-facing quiesced receipt measured against
  outgoing frames. PJ-HO-06 must add that receipt before Move is available on a
  backend; a mute flag or zero gain is not a receipt.
- `rust/src/rtc.rs#send_media_key` already uses
  `encryption().encrypt_and_send_raw_to_device` with
  `matrix_sdk_base::crypto::CollectStrategy`, and
  `experimental-send-custom-to-device` is enabled in `rust/Cargo.toml`. Handoff
  reuses the SDK seam but targets exactly one device and keeps the headers
  independent of the media-key event.
- No `CallHandoff` state machine exists. PJ-HO-05 creates it as a pure model
  with an injectable clock and emitted commands.

## Scope and trust

Eligible: an encrypted MatrixRTC call in one room, where both endpoints are
devices of the same Matrix account and the account owner has cross-signed both
devices according to the current SDK state. The UI may use the conservative
`CryptoManager` cache, but Rust rechecks trust and device identity before every
control send and receive.

Ineligible: the current device, other users' devices, unverified, unknown or
revoked devices, unencrypted MatrixRTC sessions, and legacy 1:1 peer calls.
Ordinary independent joining of those sessions stays available; it is never
presented as authenticated handoff.

The authenticated sending device comes from SDK decryption metadata of the
to-device event. A device name or a claim inside the payload cannot establish
identity. A message whose sender or recipient does not match the named endpoint
is ignored, and a third own device cannot substitute for either endpoint.

## Wire envelope

Event type `org.lightning.call.handoff`, decoded as JSON with exactly this
allow-listed schema:

```json
{
  "v": 1,
  "op": "request",
  "handoff_id": "32-lowercase-hex",
  "room_id": "!room:example.test",
  "slot_id": "m.call#room",
  "source_device": "SOURCE_DEVICE",
  "target_device": "TARGET_DEVICE",
  "source_member": {"protocol": "stable4143", "id": "source-instance"},
  "target_member": {"protocol": "stable4143", "id": "target-instance"}
}
```

Allowed `op` values are `request`, `ready`, `complete`, `cancel` and `reject`.
Every reply repeats the same immutable tuple. A legacy `source_member` or
`target_member` adds `joined_at_ms`; a stable member does not. `ready` adds a
fresh 128-bit `source_epoch` and a `previous_intent` object containing exactly
`mic_enabled` and `camera_enabled`. `complete` echoes `source_epoch`. `cancel`
and `reject` carry one allow-listed reason and no free text.

Direction is validated: `request` and `complete` are authenticated as the
target and delivered to the source; `ready` and `reject` are authenticated as
the source and delivered to the target; `cancel` may come from either named
endpoint and only cancels that matching operation. An invalid version, op,
enum, field, control character, oversized scalar, self-target, member-instance
mismatch or sender mismatch is rejected without changing the operation.

## Member instance binding

An operation is bound to the exact source member instance and target member
instance that existed when `request` was sent. Stable instances are bound by
protocol, member ID and device; legacy instances also include `joined_at_ms`.
A rejoin or a new call produces a different instance, so a delayed request,
ready, complete or cancel cannot affect it. The target must already have its
own verified membership for the room before it sends `request`.

## Protocol constants

| Constant | Value | Unit | PJ-HO-05 test |
|---|---|---|---|
| wire-type | org.lightning.call.handoff | event type | bounds.envelope |
| wire-version | 1 | version | bounds.envelope |
| envelope-cap | 4096 | decoded bytes | bounds.envelope |
| handoff-id | 32 | lowercase hex characters | bounds.envelope |
| source-epoch | 32 | lowercase hex characters | bounds.envelope |
| scalar-id-max | 255 | wire bytes | bounds.envelope |
| target-deadline | 10000 | ms | timeout.target-waiting |
| tombstones | 256 | operations | bounds.tombstones |
| tombstone-ttl | 600 | s | bounds.tombstones |
| max-response-retransmissions | 3 | messages | idempotence.same-state-response |
| max-accepted-targets | 1 | operations | target.simultaneous |
| max-outgoing-operations | 1 | operations per call | target.simultaneous |

## States

| Owner | State | Meaning |
|---|---|---|
| source | Idle | No handoff operation; the call may publish normally |
| source | Quiescing | A valid request was accepted; the fence is held and capture is stopped while measured quiescence is pending |
| source | Paused | The publishing fence is committed before the first ready attempt; the source stays muted and camera-off until explicit user action |
| source | Closed | The operation ended through complete or user leave; only a tombstone remains |
| target | Idle | No handoff operation and no temporary membership |
| target | JoiningMuted | Temporary membership is joining; the publishing fence has been held since before media construction |
| target | WaitingForReady | Request was sent and the monotonic 10 second deadline runs |
| target | Activating | A valid ready was accepted; the fence is released only for the approved intent intersection and publishing is not yet confirmed |
| target | Active | Publishing is confirmed and complete was sent; the target is an ordinary participant and the operation is tombstoned |
| target | Failed | The operation failed or expired; the temporary membership is left and the target stays muted and camera-off |

## Source transitions

| State | Event | Guard | Action | Next state | On duplicate | PJ-HO-05 test |
|---|---|---|---|---|---|---|
| Idle | request | Valid v1 envelope, current member instance, encrypted room, target owner-cross-signed, no accepted operation | Acquire fence, stop capture, await measured quiescence | Quiescing | respond-same | success.basic |
| Idle | request | Target is not owner-cross-signed or is unknown | Send reject with the untrusted reason | Idle | respond-same | identity.own-user-cross-signed-only |
| Idle | request | Source or target member instance does not match the current call | Ignore as stale | Idle | ignore | member-instance.mismatch |
| Idle | request | Any other validation failure | Send reject with the allow-listed reason | Idle | respond-same | envelope.reject-invalid |
| Idle | ready | Source never accepts ready | Ignore | Idle | ignore | direction.authenticated-endpoints |
| Idle | complete | No operation | Ignore | Idle | ignore | reorder.generated-sequences |
| Idle | cancel | No operation | Ignore | Idle | ignore | cancel.source-each-state |
| Idle | reject | Source sends reject and never receives it | Ignore | Idle | ignore | direction.authenticated-endpoints |
| Idle | trust-change | Any relevant device trust changes | Drop candidates, no operation | Idle | n/a | trust.revoked-pending |
| Idle | restart | Process restart | No auto rejoin or unmute | Idle | n/a | restart.no-auto-rejoin |
| Quiescing | request | Same tuple redelivered | No action, keep the fence | Quiescing | respond-same | idempotence.same-state-response |
| Quiescing | request | Different tuple while one request is accepted | Send reject with the busy reason | Quiescing | respond-same | target.simultaneous |
| Quiescing | quiescence | Measured receipt confirms no media frame remains publishable | Commit the source_epoch and the publishing fence before any ready send | Paused | n/a | fence.no-source-auto-resume |
| Quiescing | ready | Source never accepts ready | Ignore | Quiescing | ignore | direction.authenticated-endpoints |
| Quiescing | complete | Target sends complete before valid ready | Ignore, keep the fence | Quiescing | ignore | fence.no-target-publish-before-ready |
| Quiescing | cancel | Matching authenticated cancel before ready | Release the fence and restore the prior local intent | Idle | ignore | cancel.source-each-state |
| Quiescing | reject | Source sends reject and never receives it | Ignore | Quiescing | ignore | direction.authenticated-endpoints |
| Quiescing | loss | Quiescence acknowledgement lost or ambiguous | Keep the fence and await the quiescence deadline | Quiescing | n/a | loss.request |
| Quiescing | timeout | Measured quiescence is not confirmed in time | Send reject with the quiescence reason, restore the prior intent | Idle | n/a | timeout.source-quiescing |
| Quiescing | trust-change | Trust changes before ready | Send reject with the trust reason, restore the prior intent | Idle | n/a | trust.revoked-pending |
| Quiescing | partition | Transport lost before ready | Restore the prior intent when local media confirms it stopped; no ready was sent | Idle | n/a | partition.source |
| Quiescing | restart | Process restart | No auto rejoin or unmute | Idle | n/a | restart.no-auto-rejoin |
| Quiescing | user-leave | User leaves during quiescing | Normal bounded teardown | Closed | n/a | cancel.source-each-state |
| Paused | request | Same tuple and retransmission bound remains | Resend the identical ready with the same source_epoch | Paused | resend-ready | loss.ready |
| Paused | request | Different tuple while the operation is active | Send reject with the already-moved reason | Paused | respond-same | target.simultaneous |
| Paused | ready | Source never accepts ready | Ignore | Paused | ignore | direction.authenticated-endpoints |
| Paused | complete | Valid tuple and the echoed source_epoch matches | Normal bounded teardown | Closed | ignore | success.basic |
| Paused | complete | Wrong epoch or tuple | Ignore, keep the fence | Paused | ignore | replay.sdk-and-tombstones |
| Paused | cancel | Matching authenticated cancel after ready may have been sent | Tombstone the operation, keep the fence, stay muted and camera-off | Paused | ignore | cancel.source-each-state |
| Paused | reject | Source sends reject and never receives it | Ignore | Paused | ignore | direction.authenticated-endpoints |
| Paused | loss | Ready, complete or cancel delivery lost or indeterminate | Treat ready as possibly sent, keep the fence, never resume automatically | Paused | n/a | loss.ready |
| Paused | timeout | Operation deadline expires before complete | Keep the fence, tombstone the operation | Paused | n/a | timeout.target-waiting |
| Paused | trust-change | Trust changes after ready may have been sent | Tombstone the operation, keep the fence, never resume automatically | Paused | n/a | trust.changed-after-ready |
| Paused | partition | Transport lost after ready may have been sent | Keep the fence through automatic reconnect | Paused | n/a | partition.source |
| Paused | restart | Process restart | No auto rejoin or unmute; require an explicit user action | Idle | n/a | restart.no-auto-rejoin |
| Paused | user-leave | User leaves the paused call | Normal bounded teardown | Closed | n/a | cancel.source-each-state |
| Closed | request | Delayed request from a previous member instance | Ignore; the tombstone holds that instance | Closed | ignore | stale.new-call-isolation |
| Closed | ready | Source never accepts ready | Ignore | Closed | ignore | direction.authenticated-endpoints |
| Closed | complete | Duplicate complete after teardown | Ignore | Closed | ignore | duplicate.every-message |
| Closed | cancel | Duplicate cancel after teardown | Ignore | Closed | ignore | duplicate.every-message |
| Closed | reject | Source sends reject and never receives it | Ignore | Closed | ignore | direction.authenticated-endpoints |
| Closed | restart | Process restart | No auto rejoin or unmute | Idle | n/a | restart.no-auto-rejoin |
| Closed | user-leave | Already left | Ignore | Closed | n/a | stale.new-call-isolation |

## Target transitions

| State | Event | Guard | Action | Next state | On duplicate | PJ-HO-05 test |
|---|---|---|---|---|---|---|
| Idle | user-move | User picks a verified own-other-device candidate in the current call | Create a temporary muted membership with the publishing fence held | JoiningMuted | n/a | success.basic |
| Idle | request | Target never accepts request | Ignore | Idle | ignore | direction.authenticated-endpoints |
| Idle | ready | No pending operation | Ignore | Idle | ignore | reorder.generated-sequences |
| Idle | complete | Target sends complete and never accepts it | Ignore | Idle | ignore | direction.authenticated-endpoints |
| Idle | cancel | No pending operation | Ignore | Idle | ignore | cancel.target-each-state |
| Idle | reject | No pending operation | Ignore | Idle | ignore | reject.source-each-request |
| Idle | trust-change | Any relevant device trust changes | Drop candidates, no operation | Idle | n/a | trust.revoked-pending |
| Idle | restart | Process restart | No auto rejoin or unmute | Idle | n/a | restart.no-auto-rejoin |
| JoiningMuted | request-sent | Membership and receive readiness verified, source still owner-cross-signed | Send request and start the monotonic 10 second deadline | WaitingForReady | n/a | success.basic |
| JoiningMuted | request | Target never accepts request | Ignore | JoiningMuted | ignore | direction.authenticated-endpoints |
| JoiningMuted | ready | No request has been sent | Ignore | JoiningMuted | ignore | fence.no-target-publish-before-ready |
| JoiningMuted | complete | Target sends complete and never accepts it | Ignore | JoiningMuted | ignore | direction.authenticated-endpoints |
| JoiningMuted | cancel | No matching operation has been requested | Ignore | JoiningMuted | ignore | cancel.target-each-state |
| JoiningMuted | reject | No request has been sent | Ignore | JoiningMuted | ignore | reject.source-each-request |
| JoiningMuted | loss | Temporary membership not confirmed | Hold the fence and leave when the join deadline expires | JoiningMuted | n/a | loss.request |
| JoiningMuted | timeout | Join deadline expires | Leave the temporary membership and stay muted and camera-off | Failed | n/a | timeout.target-waiting |
| JoiningMuted | trust-change | Source or target trust changes | Leave the temporary membership and stay muted | Failed | n/a | trust.revoked-pending |
| JoiningMuted | partition | Transport lost during join | Hold the fence and keep the join deadline | JoiningMuted | n/a | partition.target |
| JoiningMuted | restart | Process restart | No auto rejoin or unmute | Idle | n/a | restart.no-auto-rejoin |
| JoiningMuted | user-leave | User cancels before request | Leave the temporary membership and stay muted | Failed | n/a | cancel.target-each-state |
| WaitingForReady | request | Target never accepts request | Ignore | WaitingForReady | ignore | direction.authenticated-endpoints |
| WaitingForReady | ready | SDK-authenticated source, tuple matches, source still owner-cross-signed, local join ready | Release the fence only for the user-approved prior-intent intersection | Activating | ignore | success.basic |
| WaitingForReady | complete | Target sends complete and never accepts it | Ignore | WaitingForReady | ignore | direction.authenticated-endpoints |
| WaitingForReady | cancel | Matching authenticated cancel | Leave the membership and stay muted | Failed | ignore | cancel.target-each-state |
| WaitingForReady | reject | Matching authenticated reject | Leave the membership, stay muted, show a finite local reason | Failed | ignore | reject.source-each-request |
| WaitingForReady | loss | Request send outcome indeterminate | Treat the request as possibly sent and wait without publishing | WaitingForReady | n/a | loss.request |
| WaitingForReady | timeout | Monotonic 10 second deadline expires | Leave the membership, stay muted, ignore late ready, tombstone | Failed | n/a | timeout.late-ready-ignored |
| WaitingForReady | trust-change | Source or target trust changes | Leave the membership and stay muted | Failed | n/a | trust.revoked-pending |
| WaitingForReady | partition | Transport lost after request | Hold the fence and keep the monotonic deadline | WaitingForReady | n/a | partition.target |
| WaitingForReady | restart | Process restart | No auto rejoin or unmute | Idle | n/a | restart.no-auto-rejoin |
| WaitingForReady | user-leave | User cancels while waiting | Leave the membership and stay muted | Failed | n/a | cancel.target-each-state |
| Activating | publish-confirmed | Capture and publishing confirmed for the approved intent | Send complete | Active | n/a | success.basic |
| Activating | request | Target never accepts request | Ignore | Activating | ignore | direction.authenticated-endpoints |
| Activating | ready | Duplicate ready | Ignore, never activate twice | Activating | ignore | duplicate.every-message |
| Activating | complete | Target sends complete and never accepts it | Ignore | Activating | ignore | direction.authenticated-endpoints |
| Activating | cancel | Matching authenticated cancel | Stop own publication, leave the membership, stay muted | Failed | ignore | cancel.target-each-state |
| Activating | reject | Matching authenticated reject | Stop own publication, leave the membership, stay muted | Failed | ignore | reject.source-each-request |
| Activating | timeout | Activation is not confirmed in time | Stop own publication, send cancel, leave the membership, stay muted | Failed | n/a | timeout.activation |
| Activating | trust-change | Source or target trust changes | Stop own publication, send cancel, leave the membership | Failed | n/a | trust.changed-after-ready |
| Activating | partition | Transport lost before publishing is confirmed | Hold the fence and keep the activation deadline | Activating | n/a | partition.target |
| Activating | restart | Process restart | No auto rejoin or unmute | Idle | n/a | restart.no-auto-rejoin |
| Activating | user-leave | User cancels activation | Stop own publication, send cancel, leave the membership | Failed | n/a | cancel.target-each-state |
| Active | request | Target never accepts request | Ignore | Active | ignore | direction.authenticated-endpoints |
| Active | ready | Late duplicate ready | Ignore, never re-activate | Active | ignore | timeout.late-ready-ignored |
| Active | complete | Target sends complete and never accepts it | Ignore | Active | ignore | direction.authenticated-endpoints |
| Active | cancel | Late cancel after completion | Ignore; the operation already completed | Active | ignore | replay.sdk-and-tombstones |
| Active | reject | Late reject after completion | Ignore | Active | ignore | replay.sdk-and-tombstones |
| Active | loss | Complete delivery unconfirmed | Resend the identical complete within the retransmission bound | Active | n/a | loss.complete |
| Active | timeout | No pending operation remains | Ignore | Active | n/a | timeout.target-waiting |
| Active | trust-change | Device trust changes during the call | No handoff action; the normal call continues | Active | n/a | trust.changed-after-ready |
| Active | partition | Transport lost after completion | Keep publishing under the valid ready, resend complete within bound if unconfirmed, never re-activate | Active | n/a | partition.target |
| Active | restart | Process restart | No auto rejoin or unmute | Idle | n/a | restart.no-auto-rejoin |
| Active | user-leave | User leaves the call | Normal bounded teardown | Idle | n/a | cancel.target-each-state |
| Failed | request | Target never accepts request | Ignore | Failed | ignore | direction.authenticated-endpoints |
| Failed | ready | Late ready after cancel or expiry | Ignore | Failed | ignore | timeout.late-ready-ignored |
| Failed | complete | Target sends complete and never accepts it | Ignore | Failed | ignore | direction.authenticated-endpoints |
| Failed | cancel | Operation already ended | Ignore | Failed | ignore | cancel.target-each-state |
| Failed | reject | Operation already ended | Ignore | Failed | ignore | reject.source-each-request |
| Failed | loss | Operation already ended | Ignore | Failed | n/a | loss.complete |
| Failed | timeout | Operation already ended | Ignore | Failed | n/a | timeout.target-waiting |
| Failed | trust-change | Operation already ended | Ignore | Failed | n/a | trust.revoked-pending |
| Failed | partition | Operation already ended | Ignore | Failed | n/a | partition.target |
| Failed | restart | Process restart | No auto rejoin or unmute | Idle | n/a | restart.no-auto-rejoin |
| Failed | user-leave | Already left | Ignore | Failed | n/a | cancel.target-each-state |

## Fault schedules

| Fault | Branch it exercises | Expected outcome | PJ-HO-05 test |
|---|---|---|---|
| loss | Request, ready, complete or cancel delivery lost or ambiguous | The source stays fenced after possible ready; the target never publishes before valid ready; an ambiguous send never authorizes automatic source resume | loss.ready |
| duplication | Every message redelivered in every state | Idempotent handling, one accepted target, at most one activation, and the cached response within the retransmission bound | duplicate.every-message |
| reordering | Every pair of messages arrives out of order, plus generated short sequences | Only the declared transition rows fire; late ready, complete, cancel and reject reach finite ignore or reject handlers; never two transmitters | reorder.generated-sequences |
| timeout | Join, ready wait, quiescence and activation deadlines | Finite local failure, leave muted, ignore late ready, and the source stays paused once ready may have been sent | timeout.target-waiting |
| trust-change | Source or target loses owner cross-signing while pending | The pending operation ends, the fence is held, and a stale cache never authorizes publication | trust.changed-after-ready |
| partition | Source or target loses transport before and after ready | The source never auto-resumes once ready may have been sent; the target follows only a valid ready | partition.source |
| restart | Either process restarts mid-operation | No auto rejoin or unmute, and no memory-only state authorizes publishing | restart.no-auto-rejoin |

## Invariants

| ID | Statement | Enforced by |
|---|---|---|
| INV-NO-AUTO-RESUME | Once a ready send has been attempted or its outcome is indeterminate, the source stays muted and camera-off until the user leaves or starts a new reverse handoff | fence.no-source-auto-resume |
| INV-FENCE-COMMIT-BEFORE-READY | The source enters Paused and commits the publishing fence before the first ready send attempt; only Quiescing has a provable path to restore local intent | fence.no-source-auto-resume |
| INV-NO-TARGET-PUBLISH-BEFORE-READY | The target holds microphone, camera and screen share off from before media construction and releases the fence only after a valid authenticated ready | fence.no-target-publish-before-ready |
| INV-ONE-TARGET | At most one outgoing operation per call at the target and one accepted target at the source; duplicate or competing requests never authorize a second target | target.simultaneous |
| INV-MEMBER-INSTANCE | An operation names exact source and target member instances; a delayed or cross-call message with a different instance is ignored and never re-targeted | member-instance.mismatch |
| INV-COOPERATIVE-ONLY | The guarantee covers cooperative Lightning clients only; a malicious or buggy client of the same account can publish without this handshake | cooperative.single-transmitter |
| INV-JOIN-ANYWAY-MUTED | Join here anyway is a separate explicit action, warns that the other device may still transmit, and starts muted with camera and screen share off | join-anyway.starts-muted |
| INV-NO-MEDIA-TRANSFER | No access token, SFU JWT, Olm session, media key, screen share or caption transcript crosses the handoff envelope | bounds.envelope |
| INV-BOUNDS | Envelope size, identifiers, tombstones, retransmissions and deadlines stay within the protocol constants | bounds.envelope |

## Publishing fence

The target holds the fence from before media construction: microphone, camera
and screen share are off, and output may be locally muted during preparation.
It releases the fence only for the intersection of the source's
`previous_intent` and its own explicit local choices, after a valid ready, a
fresh trust recheck and its own receive readiness. Camera is never enabled
without local permission. Once publishing is confirmed it sends `complete`;
if it cannot start it stops its own publication, sends `cancel` and shows a
finite local reason.

The source enters `Paused`, and thereby commits the fence, before its first
ready send attempt. It stops microphone, camera and screen share capture and
waits for the media engine's measured quiescence receipt. Only then does it
send `ready`. The receipt must be measured against actual outgoing frames, not
a UI flag or zero gain; a backend without the receipt keeps Move unavailable.
This orders cooperative publication. It cannot remove packets already in
flight, so verification measures sender publication times and receiver
observations.

No automatic source resumption after ready may have been sent. A lost or
delayed complete, cancel, timeout, trust change or partition keeps the source
muted and camera-off in `Paused`. Automatic reconnect preserves the fence. A
source failure before ready may restore its prior local state only because the
target never received authorization, and that branch is provable from local
state, never guessed from a missing acknowledgement. Once the send outcome is
indeterminate, ready is treated as possibly sent.

If the target times out before ready it leaves its temporary membership, stays
muted and ignores late ready. An unreachable source fails closed. Full process
restart never auto-rejoins or unmutes.

## Threat model

The guarantee is limited to cooperative Lightning clients. A malicious, buggy
or differently built client on the same account can publish without this
handshake; the protocol prevents accidental double publication, not a hostile
endpoint. SDK E2EE protects media content, not client behaviour.

The homeserver sees to-device metadata only: event type, sender and recipient
devices, timing and ciphertext size. It cannot read the envelope. Other own
devices do not receive the to-device event. Logs record categories and counts,
never handoff IDs, member instances or payload fields.

Replay is bounded by SDK Olm replay protection plus the versioned operation
tuple, the source epoch, the exact member instances and the ten minute
tombstone window. A third device cannot answer for an endpoint. Trust changes
invalidate pending offers, and an absent or failed device list never grants
eligibility.

Explicit Join here anyway is a different action, not a successful handoff: it
warns that the other device may still be transmitting, creates a second
participant only on user choice, starts locally muted with camera and screen
share off, and leaves enabling media to the ordinary call controls. It is
never automatic and never shown as a transfer.

## UI contract

A small prejoin message and a Move call here action in the existing call
surface; no new permanent toolbar. The named source device comes from current
account metadata only. Progress states are Joining, Waiting for other device,
Moving, Moved and Failed, each with a finite translated reason. The source
shows Call moved to another device or Paused for move. Cancellation is
keyboard accessible. Screen sharing visibly stops and never starts on the
target; caption text is not transferred and target captions stay separately
opt-in.

## Rejected alternatives

The decision record above is the frozen choice. The dangerous substitutes are
listed there: plaintext or room events, custom cryptography, media-key or JWT
transfer, display-trust authorization, fan-out to every own device, automatic
resume after an ambiguous ready, and legacy 1:1 peer-call handoff. Each is
rejected for the reason recorded in that table and must not be reintroduced by
an implementation card without a new reviewed amendment.

## Planned PJ-HO-05 cases

These case names are the test oracles referenced above. PJ-HO-05 registers
them and must keep every row mapped; a rename is a reviewed change to this
file.

| Case | Covers |
|---|---|
| success.basic | Request, ready and complete happy path; the source fence commits before the target publishes |
| envelope.reject-invalid | Version, op, field, control-character, size and self-target validation |
| direction.authenticated-endpoints | Each operation from the wrong sender or recipient, including a third own device |
| identity.own-user-cross-signed-only | Verified but not owner-cross-signed, unknown, revoked, and current-device exclusion |
| member-instance.mismatch | Legacy rejoin, stable member ID, and stale cross-call request binding |
| bounds.envelope | Envelope cap, random ID shape, scalar bound, and no media-key or JWT fields |
| bounds.tombstones | Tombstone count, ten minute expiry, and oldest-discard behavior |
| idempotence.same-state-response | Duplicate returns the same cached response within the retransmission bound |
| duplicate.every-message | Every message duplicated in every state without a second activation |
| target.simultaneous | Two targets, one outgoing operation, and a competing request rejected |
| loss.request | Request send lost or indeterminate; the target never publishes |
| loss.ready | Ready send lost or indeterminate; the source stays paused with no automatic resume |
| loss.complete | Complete lost; bounded identical resend and no re-activation |
| reorder.generated-sequences | Generated short out-of-order sequences fire only declared rows |
| timeout.target-waiting | Monotonic ten second deadline and late-ready rejection |
| timeout.source-quiescing | Quiescence timeout restores before ready, rejects, and keeps the target fenced |
| timeout.activation | Activation deadline stops publication and sends cancel |
| timeout.late-ready-ignored | Late ready after Failed or Active is ignored |
| cancel.source-each-state | Source-side cancel in every state; after ready the source stays paused |
| cancel.target-each-state | Target-side cancel in every state; the target stays muted |
| reject.source-each-request | Source rejects each invalid request reason; the target fails muted |
| trust.revoked-pending | Trust change before ready ends the pending operation and fails closed |
| trust.changed-after-ready | Trust change after ready keeps the fence and never auto-resumes |
| partition.source | Source partition before and after ready; never auto-resumes |
| partition.target | Target partition holds the fence until the deadline and follows a valid ready |
| restart.no-auto-rejoin | Process restart never auto-rejoins or unmutes |
| replay.sdk-and-tombstones | SDK replay rejection and duplicates after the tombstone |
| stale.new-call-isolation | An old operation cannot affect a new call generation |
| fence.no-source-auto-resume | Property test: after any ready attempt the cooperative source never resumes automatically |
| fence.no-target-publish-before-ready | Target microphone, camera and screen share stay off until a valid ready |
| cooperative.single-transmitter | Independent publisher count stays at most one on cooperative automatic paths |
| join-anyway.starts-muted | Explicit join-anyway starts muted and camera-off, warns, and is not a success |
