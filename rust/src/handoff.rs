//! Handoff v1 transport: bounded envelope, SDK Olm to-device delivery and the
//! owner cross-signing gate described in docs/call-handoff.md.

use std::collections::{HashMap, HashSet, VecDeque};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, Instant};

use matrix_sdk::deserialized_responses::EncryptionInfo;
use matrix_sdk::encryption::identities::Device;
use matrix_sdk::event_handler::EventHandlerDropGuard;
use matrix_sdk::ruma::events::macros::EventContent;
use matrix_sdk::ruma::events::{AnyToDeviceEvent, AnyToDeviceEventContent};
use matrix_sdk::ruma::serde::Raw;
use matrix_sdk::ruma::UserId;
use matrix_sdk::Client;
use matrix_sdk_base::crypto::CollectStrategy;
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};

use crate::rooms::require_client;
use crate::timeline::TimelineRegistry;
use crate::{enqueue, RustClient};

pub(crate) const EVENT_TYPE: &str = "org.lightning.call.handoff";
pub(crate) const WIRE_VERSION: u8 = 1;
pub(crate) const MAX_DECODED: usize = 4096;
pub(crate) const MAX_SCALAR: usize = 255;
pub(crate) const ID_HEX_LEN: usize = 32;
pub(crate) const MAX_TOMBSTONES: usize = 256;
pub(crate) const TOMBSTONE_TTL: Duration = Duration::from_secs(600);

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub(crate) enum Op {
    Request,
    Ready,
    Complete,
    Cancel,
    Reject,
}

impl Op {
    pub(crate) fn as_str(self) -> &'static str {
        match self {
            Op::Request => "request",
            Op::Ready => "ready",
            Op::Complete => "complete",
            Op::Cancel => "cancel",
            Op::Reject => "reject",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub(crate) enum Reason {
    Timeout,
    Cancelled,
    Quiescence,
    Untrusted,
    Busy,
    Failed,
    Unsupported,
    Closed,
}

impl Reason {
    pub(crate) fn as_str(self) -> &'static str {
        match self {
            Reason::Timeout => "timeout",
            Reason::Cancelled => "cancelled",
            Reason::Quiescence => "quiescence",
            Reason::Untrusted => "untrusted",
            Reason::Busy => "busy",
            Reason::Failed => "failed",
            Reason::Unsupported => "unsupported",
            Reason::Closed => "closed",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub(crate) enum Role {
    #[serde(rename = "source")]
    Source,
    #[serde(rename = "target")]
    Target,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub(crate) enum Protocol {
    #[serde(rename = "stable4143")]
    Stable4143,
    #[serde(rename = "legacy3401")]
    Legacy3401,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct WireMember {
    pub(crate) protocol: Protocol,
    pub(crate) id: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub(crate) joined_at_ms: Option<u64>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct Intent {
    pub(crate) mic_enabled: bool,
    pub(crate) camera_enabled: bool,
}

#[allow(unexpected_cfgs)]
#[derive(Clone, Debug, Deserialize, Serialize, EventContent)]
#[ruma_event(type = "org.lightning.call.handoff", kind = ToDevice)]
#[serde(deny_unknown_fields)]
pub(crate) struct HandoffEventContent {
    pub(crate) v: u8,
    pub(crate) op: Op,
    pub(crate) handoff_id: String,
    pub(crate) room_id: String,
    pub(crate) slot_id: String,
    pub(crate) source_device: String,
    pub(crate) target_device: String,
    pub(crate) source_member: WireMember,
    pub(crate) target_member: WireMember,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub(crate) source_epoch: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub(crate) previous_intent: Option<Intent>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub(crate) reason: Option<Reason>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct Envelope {
    pub(crate) op: Op,
    pub(crate) handoff_id: String,
    pub(crate) room_id: String,
    pub(crate) slot_id: String,
    pub(crate) source_device: String,
    pub(crate) target_device: String,
    pub(crate) source_member: WireMember,
    pub(crate) target_member: WireMember,
    pub(crate) source_epoch: Option<String>,
    pub(crate) previous_intent: Option<Intent>,
    pub(crate) reason: Option<Reason>,
}

impl Envelope {
    fn to_value(&self) -> Value {
        let mut value = json!({
            "v": WIRE_VERSION,
            "op": self.op,
            "handoff_id": self.handoff_id,
            "room_id": self.room_id,
            "slot_id": self.slot_id,
            "source_device": self.source_device,
            "target_device": self.target_device,
            "source_member": self.source_member,
            "target_member": self.target_member,
        });
        if let Some(epoch) = &self.source_epoch {
            value["source_epoch"] = json!(epoch);
        }
        if let Some(intent) = &self.previous_intent {
            value["previous_intent"] = json!(intent);
        }
        if let Some(reason) = self.reason {
            value["reason"] = json!(reason);
        }
        value
    }

    pub(crate) fn payload(&self, lifecycle: u64) -> Value {
        json!({
            "type": "call_handoff",
            "lifecycle": lifecycle,
            "op": self.op.as_str(),
            "handoff_id": self.handoff_id,
            "room_id": self.room_id,
            "slot_id": self.slot_id,
            "source_member": self.source_member,
            "target_member": self.target_member,
            "source_epoch": self.source_epoch,
            "previous_intent": self.previous_intent,
            "reason": self.reason.map(Reason::as_str),
        })
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Reject {
    Plaintext,
    NoSenderDevice,
    NoSenderUser,
    OtherUser,
    SenderMismatch,
    NoOperation,
    Busy,
    StaleInstance,
    WrongDevice,
    WrongDirection,
    Untrusted,
    NotReady,
    EpochMismatch,
    MissingEpoch,
    Malformed,
    TooLarge,
}

impl Reject {
    pub(crate) fn as_str(self) -> &'static str {
        match self {
            Reject::Plaintext => "plaintext",
            Reject::NoSenderDevice => "no_sender_device",
            Reject::NoSenderUser => "no_sender_user",
            Reject::OtherUser => "other_user",
            Reject::SenderMismatch => "sender_mismatch",
            Reject::NoOperation => "no_operation",
            Reject::Busy => "busy",
            Reject::StaleInstance => "stale_instance",
            Reject::WrongDevice => "wrong_device",
            Reject::WrongDirection => "wrong_direction",
            Reject::Untrusted => "untrusted",
            Reject::NotReady => "not_ready",
            Reject::EpochMismatch => "epoch_mismatch",
            Reject::MissingEpoch => "missing_epoch",
            Reject::Malformed => "malformed",
            Reject::TooLarge => "too_large",
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct TrustFacts {
    pub(crate) source: bool,
    pub(crate) target: bool,
}

#[derive(Clone, Copy, Debug, Default)]
pub(crate) struct AdmissionAuth<'a> {
    pub(crate) own_user: &'a str,
    pub(crate) own_device: &'a str,
    pub(crate) sender_user: Option<&'a str>,
    pub(crate) sender_device: Option<&'a str>,
    pub(crate) envelope_sender: Option<&'a str>,
    pub(crate) encrypted: bool,
}

fn sane(value: &str, max: usize) -> bool {
    !value.is_empty() && value.len() <= max && !value.chars().any(char::is_control)
}

fn hex32(value: &str) -> bool {
    value.len() == ID_HEX_LEN
        && value
            .bytes()
            .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
}

fn valid_member(member: &WireMember) -> bool {
    if !sane(&member.id, MAX_SCALAR) {
        return false;
    }
    match member.protocol {
        Protocol::Stable4143 => member.joined_at_ms.is_none(),
        Protocol::Legacy3401 => member.joined_at_ms.is_some(),
    }
}

fn validate_member(member: WireMember) -> Result<WireMember, Reject> {
    valid_member(&member)
        .then_some(member)
        .ok_or(Reject::Malformed)
}

pub(crate) fn decode(value: &Value) -> Result<Envelope, Reject> {
    let encoded = serde_json::to_vec(value).map_err(|_| Reject::Malformed)?;
    if encoded.len() > MAX_DECODED {
        return Err(Reject::TooLarge);
    }
    let content: HandoffEventContent =
        serde_json::from_value(value.clone()).map_err(|_| Reject::Malformed)?;
    if content.v != WIRE_VERSION {
        return Err(Reject::Malformed);
    }
    if !hex32(&content.handoff_id) {
        return Err(Reject::Malformed);
    }
    if !sane(&content.room_id, MAX_SCALAR)
        || !sane(&content.slot_id, MAX_SCALAR)
        || !sane(&content.source_device, MAX_SCALAR)
        || !sane(&content.target_device, MAX_SCALAR)
    {
        return Err(Reject::Malformed);
    }
    if content.source_device == content.target_device {
        return Err(Reject::Malformed);
    }
    let source_member = validate_member(content.source_member)?;
    let target_member = validate_member(content.target_member)?;
    match content.op {
        Op::Request => {
            if content.source_epoch.is_some()
                || content.previous_intent.is_some()
                || content.reason.is_some()
            {
                return Err(Reject::Malformed);
            }
        }
        Op::Ready => {
            let Some(epoch) = content.source_epoch.as_deref() else {
                return Err(Reject::MissingEpoch);
            };
            if !hex32(epoch) {
                return Err(Reject::Malformed);
            }
            if content.previous_intent.is_none() || content.reason.is_some() {
                return Err(Reject::Malformed);
            }
        }
        Op::Complete => {
            let Some(epoch) = content.source_epoch.as_deref() else {
                return Err(Reject::MissingEpoch);
            };
            if !hex32(epoch) || content.previous_intent.is_some() || content.reason.is_some() {
                return Err(Reject::Malformed);
            }
        }
        Op::Cancel | Op::Reject => {
            if content.source_epoch.is_some()
                || content.previous_intent.is_some()
                || content.reason.is_none()
            {
                return Err(Reject::Malformed);
            }
        }
    }
    Ok(Envelope {
        op: content.op,
        handoff_id: content.handoff_id,
        room_id: content.room_id,
        slot_id: content.slot_id,
        source_device: content.source_device,
        target_device: content.target_device,
        source_member,
        target_member,
        source_epoch: content.source_epoch,
        previous_intent: content.previous_intent,
        reason: content.reason,
    })
}

pub(crate) fn decode_str(value: &str) -> Result<Envelope, Reject> {
    if value.len() > MAX_DECODED {
        return Err(Reject::TooLarge);
    }
    let parsed: Value = serde_json::from_str(value).map_err(|_| Reject::Malformed)?;
    decode(&parsed)
}

/// Bounds the original inbound content bytes before the canonical checks.
pub(crate) fn decode_raw_content(raw: &str) -> Result<Envelope, Reject> {
    if raw.len() > MAX_DECODED {
        return Err(Reject::TooLarge);
    }
    let parsed: Value = serde_json::from_str(raw).map_err(|_| Reject::Malformed)?;
    decode(&parsed)
}

fn current_payload(timelines: &TimelineRegistry, lifecycle: u64, env: &Envelope) -> Option<Value> {
    timelines
        .lifecycle_current(lifecycle)
        .then(|| env.payload(lifecycle))
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Phase {
    Idle,
    Quiescing,
    PausedCommitted,
    WaitingReady,
    Activating,
    Active,
    Closed,
    Failed,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Admission {
    emit: bool,
}

#[derive(Debug, Default)]
struct State {
    phase: Option<Phase>,
    epoch: Option<String>,
    last_op: Option<Op>,
}

pub(crate) struct Binding {
    pub(crate) room_id: String,
    pub(crate) slot_id: String,
    pub(crate) handoff_id: String,
    pub(crate) role: Role,
    pub(crate) source_device: String,
    pub(crate) target_device: String,
    pub(crate) source_member: WireMember,
    pub(crate) target_member: WireMember,
    state: Mutex<State>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct BindingJson {
    room_id: String,
    slot_id: String,
    role: Role,
    handoff_id: String,
    source_device: String,
    target_device: String,
    source_member: WireMember,
    target_member: WireMember,
}

impl Binding {
    fn parse(value: &str) -> Result<Self, String> {
        if value.len() > MAX_DECODED {
            return Err("invalid binding".to_owned());
        }
        let json: BindingJson =
            serde_json::from_str(value).map_err(|_| "invalid binding".to_owned())?;
        if !hex32(&json.handoff_id)
            || !sane(&json.room_id, MAX_SCALAR)
            || !sane(&json.slot_id, MAX_SCALAR)
            || !sane(&json.source_device, MAX_SCALAR)
            || !sane(&json.target_device, MAX_SCALAR)
            || json.source_device == json.target_device
            || !valid_member(&json.source_member)
            || !valid_member(&json.target_member)
        {
            return Err("invalid binding".to_owned());
        }
        Ok(Self {
            room_id: json.room_id,
            slot_id: json.slot_id,
            handoff_id: json.handoff_id,
            role: json.role,
            source_device: json.source_device,
            target_device: json.target_device,
            source_member: json.source_member,
            target_member: json.target_member,
            state: Mutex::new(State {
                phase: Some(Phase::Idle),
                ..Default::default()
            }),
        })
    }

    fn phase(&self) -> Phase {
        self.state
            .lock()
            .ok()
            .and_then(|state| state.phase)
            .unwrap_or(Phase::Closed)
    }

    fn epoch(&self) -> Option<String> {
        self.state.lock().ok().and_then(|state| state.epoch.clone())
    }

    fn matches(&self, env: &Envelope) -> Result<(), Reject> {
        if env.handoff_id != self.handoff_id {
            return if self.phase() == Phase::Idle {
                Err(Reject::NoOperation)
            } else {
                Err(Reject::Busy)
            };
        }
        if env.room_id != self.room_id
            || env.slot_id != self.slot_id
            || env.source_device != self.source_device
            || env.target_device != self.target_device
            || env.source_member != self.source_member
            || env.target_member != self.target_member
        {
            return Err(Reject::StaleInstance);
        }
        Ok(())
    }

    fn admit(
        &self,
        env: &Envelope,
        auth: &AdmissionAuth<'_>,
        trust: TrustFacts,
    ) -> Result<Admission, Reject> {
        if !auth.encrypted {
            return Err(Reject::Plaintext);
        }
        let sender_user = auth.sender_user.ok_or(Reject::NoSenderUser)?;
        let sender_device = auth.sender_device.ok_or(Reject::NoSenderDevice)?;
        if sender_user != auth.own_user {
            return Err(Reject::OtherUser);
        }
        if auth.envelope_sender != Some(sender_user) {
            return Err(Reject::SenderMismatch);
        }
        if sender_device == auth.own_device {
            return Err(Reject::WrongDevice);
        }
        self.matches(env)?;
        match self.role {
            Role::Source => {
                if env.source_device != auth.own_device || env.target_device != sender_device {
                    return Err(Reject::WrongDevice);
                }
                if !matches!(env.op, Op::Request | Op::Complete | Op::Cancel) {
                    return Err(Reject::WrongDirection);
                }
            }
            Role::Target => {
                if env.target_device != auth.own_device || env.source_device != sender_device {
                    return Err(Reject::WrongDevice);
                }
                if !matches!(env.op, Op::Ready | Op::Reject | Op::Cancel) {
                    return Err(Reject::WrongDirection);
                }
            }
        }
        if !trust.source || !trust.target {
            return Err(Reject::Untrusted);
        }
        let mut state = self.state.lock().map_err(|_| Reject::Malformed)?;
        match env.op {
            Op::Request => {
                if matches!(
                    state.phase,
                    Some(Phase::Quiescing) | Some(Phase::PausedCommitted)
                ) {
                    return Ok(Admission { emit: true });
                }
                if state.phase != Some(Phase::Idle) {
                    return Err(Reject::Busy);
                }
                state.phase = Some(Phase::Quiescing);
                state.last_op = Some(Op::Request);
            }
            Op::Ready => {
                if state.phase == Some(Phase::Activating) && state.last_op == Some(Op::Ready) {
                    return Ok(Admission { emit: false });
                }
                if state.phase != Some(Phase::WaitingReady) {
                    return Err(Reject::NotReady);
                }
                state.epoch = env.source_epoch.clone();
                state.phase = Some(Phase::Activating);
                state.last_op = Some(Op::Ready);
            }
            Op::Complete => {
                if state.phase == Some(Phase::Closed) {
                    return Ok(Admission { emit: false });
                }
                if state.phase != Some(Phase::PausedCommitted) {
                    return Err(Reject::NotReady);
                }
                if state.epoch.as_deref() != env.source_epoch.as_deref() {
                    return Err(Reject::EpochMismatch);
                }
                state.phase = Some(Phase::Closed);
                state.last_op = Some(Op::Complete);
            }
            Op::Cancel => {
                if matches!(
                    state.phase,
                    Some(Phase::Idle) | Some(Phase::Closed) | Some(Phase::Failed) | None
                ) {
                    return Ok(Admission { emit: false });
                }
                state.phase = Some(match self.role {
                    Role::Source => Phase::Closed,
                    Role::Target => Phase::Failed,
                });
                state.last_op = Some(Op::Cancel);
            }
            Op::Reject => {
                if state.phase == Some(Phase::Failed) {
                    return Ok(Admission { emit: false });
                }
                if !matches!(
                    state.phase,
                    Some(Phase::WaitingReady) | Some(Phase::Activating)
                ) {
                    return Err(Reject::NotReady);
                }
                state.phase = Some(Phase::Failed);
                state.last_op = Some(Op::Reject);
            }
        }
        Ok(Admission { emit: true })
    }

    fn commit_outbound(&self, env: &Envelope) -> Result<(), Reject> {
        self.matches(env)?;
        let mut state = self.state.lock().map_err(|_| Reject::Malformed)?;
        match (self.role, env.op) {
            (Role::Target, Op::Request) => {
                if state.phase == Some(Phase::WaitingReady) {
                    return Ok(());
                }
                if state.phase != Some(Phase::Idle) {
                    return Err(Reject::NotReady);
                }
                state.phase = Some(Phase::WaitingReady);
                state.last_op = Some(Op::Request);
            }
            (Role::Target, Op::Complete) => {
                if state.phase == Some(Phase::Active) {
                    if state.epoch.as_deref() != env.source_epoch.as_deref() {
                        return Err(Reject::EpochMismatch);
                    }
                    return Ok(());
                }
                if state.phase != Some(Phase::Activating) {
                    return Err(Reject::NotReady);
                }
                if state.epoch.as_deref() != env.source_epoch.as_deref() {
                    return Err(Reject::EpochMismatch);
                }
                state.phase = Some(Phase::Active);
                state.last_op = Some(Op::Complete);
            }
            (Role::Target, Op::Cancel) => {
                if !matches!(
                    state.phase,
                    Some(Phase::WaitingReady) | Some(Phase::Activating)
                ) {
                    return Err(Reject::NotReady);
                }
                state.phase = Some(Phase::Failed);
                state.last_op = Some(Op::Cancel);
            }
            (Role::Source, Op::Ready) => {
                if state.phase == Some(Phase::PausedCommitted) {
                    if state.epoch.as_deref() != env.source_epoch.as_deref() {
                        return Err(Reject::EpochMismatch);
                    }
                    return Ok(());
                }
                if state.phase != Some(Phase::Quiescing) {
                    return Err(Reject::NotReady);
                }
                state.epoch = env.source_epoch.clone();
                state.phase = Some(Phase::PausedCommitted);
                state.last_op = Some(Op::Ready);
            }
            (Role::Source, Op::Reject) => {
                if !matches!(state.phase, Some(Phase::Idle) | Some(Phase::Quiescing)) {
                    return Err(Reject::NotReady);
                }
                state.phase = Some(Phase::Closed);
                state.last_op = Some(Op::Reject);
            }
            (Role::Source, Op::Cancel) => {
                if !matches!(
                    state.phase,
                    Some(Phase::Quiescing) | Some(Phase::PausedCommitted)
                ) {
                    return Err(Reject::NotReady);
                }
                state.phase = Some(Phase::Closed);
                state.last_op = Some(Op::Cancel);
            }
            _ => return Err(Reject::WrongDirection),
        }
        Ok(())
    }
}

#[derive(Debug, Default)]
struct Tombstones {
    order: VecDeque<String>,
    expires: HashMap<String, Instant>,
    set: HashSet<String>,
}

impl Tombstones {
    fn prune(&mut self, now: Instant) {
        while let Some(front) = self.order.front() {
            match self.expires.get(front) {
                Some(at) if *at > now => break,
                _ => {
                    if let Some(id) = self.order.pop_front() {
                        self.expires.remove(&id);
                        self.set.remove(&id);
                    }
                }
            }
        }
    }

    fn insert(&mut self, id: String, now: Instant) {
        self.prune(now);
        if self.set.contains(&id) {
            return;
        }
        while self.order.len() >= MAX_TOMBSTONES {
            if let Some(old) = self.order.pop_front() {
                self.expires.remove(&old);
                self.set.remove(&old);
            }
        }
        self.expires.insert(id.clone(), now + TOMBSTONE_TTL);
        self.set.insert(id.clone());
        self.order.push_back(id);
    }

    fn contains(&mut self, id: &str, now: Instant) -> bool {
        self.prune(now);
        self.set.contains(id)
    }
}

#[derive(Default)]
struct Registry {
    bindings: HashMap<u64, Arc<Binding>>,
    tombstones: HashMap<u64, Tombstones>,
}

impl Registry {
    fn begin(&mut self, bridge_id: u64, value: &str, now: Instant) -> Result<(), String> {
        let binding = Binding::parse(value)?;
        if self
            .tombstones
            .get_mut(&bridge_id)
            .is_some_and(|marks| marks.contains(&binding.handoff_id, now))
        {
            return Err("replayed handoff".to_owned());
        }
        let new_id = binding.handoff_id.clone();
        if let Some(prev) = self.bindings.insert(bridge_id, Arc::new(binding)) {
            if prev.handoff_id != new_id {
                self.tombstones
                    .entry(bridge_id)
                    .or_default()
                    .insert(prev.handoff_id.clone(), now);
            }
        }
        Ok(())
    }

    fn finish(&mut self, bridge_id: u64, handoff_id: &str, now: Instant) {
        if !hex32(handoff_id) {
            return;
        }
        let current = self
            .bindings
            .get(&bridge_id)
            .is_some_and(|binding| binding.handoff_id == handoff_id);
        if current {
            self.bindings.remove(&bridge_id);
        }
        self.tombstones
            .entry(bridge_id)
            .or_default()
            .insert(handoff_id.to_owned(), now);
    }

    fn forget(&mut self, bridge_id: u64) {
        self.bindings.remove(&bridge_id);
        self.tombstones.remove(&bridge_id);
    }

    fn current(&self, bridge_id: u64) -> Option<Arc<Binding>> {
        self.bindings.get(&bridge_id).cloned()
    }

    fn admit_current(
        &self,
        bridge_id: u64,
        expected: &Arc<Binding>,
        env: &Envelope,
        auth: &AdmissionAuth<'_>,
        trust: TrustFacts,
    ) -> Option<Admission> {
        let current = self.bindings.get(&bridge_id)?;
        if !Arc::ptr_eq(current, expected) {
            return None;
        }
        expected.admit(env, auth, trust).ok()
    }

    fn commit_current(&self, bridge_id: u64, expected: &Arc<Binding>, env: &Envelope) -> bool {
        let Some(current) = self.bindings.get(&bridge_id) else {
            return false;
        };
        if !Arc::ptr_eq(current, expected) {
            return false;
        }
        expected.commit_outbound(env).is_ok()
    }

    #[cfg(test)]
    fn tombstone_count(&mut self, bridge_id: u64, now: Instant) -> usize {
        match self.tombstones.get_mut(&bridge_id) {
            Some(marks) => {
                marks.prune(now);
                marks.set.len()
            }
            None => 0,
        }
    }
}

static REGISTRY: OnceLock<Mutex<Registry>> = OnceLock::new();

fn registry() -> &'static Mutex<Registry> {
    REGISTRY.get_or_init(|| Mutex::new(Registry::default()))
}

pub(crate) fn begin(bridge_id: u64, value: &str) -> Result<(), String> {
    let mut guard = registry()
        .lock()
        .map_err(|_| "handoff unavailable".to_owned())?;
    guard.begin(bridge_id, value, Instant::now())
}

pub(crate) fn finish(bridge_id: u64, handoff_id: &str) {
    if let Ok(mut guard) = registry().lock() {
        guard.finish(bridge_id, handoff_id, Instant::now());
    }
}

pub(crate) fn forget(bridge_id: u64) {
    if let Ok(mut guard) = registry().lock() {
        guard.forget(bridge_id);
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct SendPlan {
    pub(crate) user: String,
    pub(crate) device: String,
    pub(crate) op: Op,
    pub(crate) content: Value,
}

pub(crate) fn outbound_plan(
    env: &Envelope,
    binding: &Binding,
    own_user: &str,
    own_device: &str,
) -> Result<SendPlan, Reject> {
    binding.matches(env)?;
    let peer = match binding.role {
        Role::Source => {
            if env.source_device != own_device {
                return Err(Reject::WrongDevice);
            }
            if !matches!(env.op, Op::Ready | Op::Reject | Op::Cancel) {
                return Err(Reject::WrongDirection);
            }
            env.target_device.clone()
        }
        Role::Target => {
            if env.target_device != own_device {
                return Err(Reject::WrongDevice);
            }
            if !matches!(env.op, Op::Request | Op::Complete | Op::Cancel) {
                return Err(Reject::WrongDirection);
            }
            env.source_device.clone()
        }
    };
    if peer.is_empty() || peer == own_device {
        return Err(Reject::WrongDevice);
    }
    if env.op == Op::Complete && binding.epoch().as_deref() != env.source_epoch.as_deref() {
        return Err(Reject::EpochMismatch);
    }
    Ok(SendPlan {
        user: own_user.to_owned(),
        device: peer,
        op: env.op,
        content: env.to_value(),
    })
}

async fn cross_signed_devices(
    client: &Client,
    own_user: &str,
    own_device: &str,
    peer_device: &str,
) -> Option<(Device, bool, bool)> {
    let user = UserId::parse(own_user).ok()?;
    let own = matrix_sdk::ruma::OwnedDeviceId::from(own_device);
    let peer = matrix_sdk::ruma::OwnedDeviceId::from(peer_device);
    if own == peer {
        return None;
    }
    let own = client
        .encryption()
        .get_device(&user, &own)
        .await
        .ok()
        .flatten();
    let peer = client
        .encryption()
        .get_device(&user, &peer)
        .await
        .ok()
        .flatten()?;
    if peer.user_id().as_str() != own_user || peer.device_id().as_str() != peer_device {
        return None;
    }
    Some((
        peer.clone(),
        own.is_some_and(|device| device.is_cross_signed_by_owner()),
        peer.is_cross_signed_by_owner(),
    ))
}

fn reject_error(reject: Reject) -> String {
    reject.as_str().to_owned()
}

pub(crate) fn send(bridge: &RustClient, envelope_json: &str, op_id: u64) -> Result<(), String> {
    let env = decode_str(envelope_json).map_err(reject_error)?;
    let client = require_client(bridge)?;
    let own_user = client
        .user_id()
        .ok_or_else(|| "no session".to_owned())?
        .to_string();
    let own_device = client
        .device_id()
        .ok_or_else(|| "no session".to_owned())?
        .to_string();
    let binding = registry()
        .lock()
        .map_err(|_| "handoff unavailable".to_owned())?
        .current(bridge.bridge_id)
        .ok_or_else(|| "no handoff operation".to_owned())?;
    let plan = outbound_plan(&env, &binding, &own_user, &own_device).map_err(reject_error)?;
    let bridge_id = bridge.bridge_id;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let Some((peer, own_trusted, peer_trusted)) =
            cross_signed_devices(&client, &plan.user, &own_device, &plan.device).await
        else {
            emit_sent(
                &events,
                &timelines,
                lifecycle,
                op_id,
                plan.op,
                false,
                "untrusted",
            );
            return;
        };
        if !own_trusted || !peer_trusted {
            emit_sent(
                &events,
                &timelines,
                lifecycle,
                op_id,
                plan.op,
                false,
                "untrusted",
            );
            return;
        }
        let committed = registry()
            .lock()
            .map(|guard| guard.commit_current(bridge_id, &binding, &env))
            .unwrap_or(false);
        if !committed {
            emit_sent(
                &events, &timelines, lifecycle, op_id, plan.op, false, "stale",
            );
            return;
        }
        let Some(raw) = Raw::new(&plan.content)
            .ok()
            .map(|raw| raw.cast_unchecked::<AnyToDeviceEventContent>())
        else {
            emit_sent(
                &events, &timelines, lifecycle, op_id, plan.op, false, "invalid",
            );
            return;
        };
        let result = client
            .encryption()
            .encrypt_and_send_raw_to_device(
                vec![&peer],
                EVENT_TYPE,
                raw,
                CollectStrategy::IdentityBasedStrategy,
            )
            .await;
        match result {
            Ok(failures) if failures.is_empty() => {
                emit_sent(&events, &timelines, lifecycle, op_id, plan.op, true, "");
            }
            Ok(_) => {
                emit_sent(
                    &events,
                    &timelines,
                    lifecycle,
                    op_id,
                    plan.op,
                    false,
                    "undelivered",
                );
            }
            Err(_) => {
                emit_sent(
                    &events,
                    &timelines,
                    lifecycle,
                    op_id,
                    plan.op,
                    false,
                    "send_failed",
                );
            }
        }
    });
    Ok(())
}

fn emit_sent(
    events: &Arc<Mutex<VecDeque<String>>>,
    timelines: &Arc<TimelineRegistry>,
    lifecycle: u64,
    op_id: u64,
    op: Op,
    ok: bool,
    category: &'static str,
) {
    if !timelines.lifecycle_current(lifecycle) {
        return;
    }
    enqueue(
        events,
        json!({
            "type": "call_handoff_sent",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "op": op.as_str(),
            "ok": ok,
            "category": category,
        }),
    );
}

pub(crate) struct HandoffHandlerGuards {
    _guards: Vec<EventHandlerDropGuard>,
}

pub(crate) fn register_handoff_handlers(
    client: &Client,
    events: &Arc<Mutex<VecDeque<String>>>,
    timelines: &Arc<TimelineRegistry>,
    bridge_id: u64,
) -> HandoffHandlerGuards {
    let events = Arc::clone(events);
    let timelines = Arc::clone(timelines);
    let handler_client = client.clone();
    let handle = client.add_event_handler(
        move |ev: Raw<AnyToDeviceEvent>, encryption: Option<EncryptionInfo>| {
            let events = Arc::clone(&events);
            let timelines = Arc::clone(&timelines);
            let handler_client = handler_client.clone();
            async move {
                admit_inbound(
                    &handler_client,
                    &events,
                    &timelines,
                    bridge_id,
                    &ev,
                    encryption,
                )
                .await;
            }
        },
    );
    HandoffHandlerGuards {
        _guards: vec![client.event_handler_drop_guard(handle)],
    }
}

async fn admit_inbound(
    client: &Client,
    events: &Arc<Mutex<VecDeque<String>>>,
    timelines: &Arc<TimelineRegistry>,
    bridge_id: u64,
    ev: &Raw<AnyToDeviceEvent>,
    encryption: Option<EncryptionInfo>,
) {
    let lifecycle = timelines.lifecycle();
    let Some(encryption) = encryption else {
        return;
    };
    let Some(own_user) = client.user_id().map(ToString::to_string) else {
        return;
    };
    let Some(own_device) = client.device_id().map(ToString::to_string) else {
        return;
    };
    let event_type = ev.get_field::<String>("type").ok().flatten();
    if event_type.as_deref() != Some(EVENT_TYPE) {
        return;
    }
    let Ok(Some(content)) = ev.get_field::<Raw<Value>>("content") else {
        return;
    };
    let Ok(env) = decode_raw_content(content.json().get()) else {
        return;
    };
    let Some(binding) = registry()
        .lock()
        .ok()
        .and_then(|guard| guard.current(bridge_id))
    else {
        return;
    };
    if binding.matches(&env).is_err() {
        return;
    }
    let peer_device = match binding.role {
        Role::Source => binding.target_device.as_str(),
        Role::Target => binding.source_device.as_str(),
    };
    let sender_user = encryption.sender.to_string();
    let sender_device = encryption.sender_device.as_ref().map(ToString::to_string);
    let envelope_sender = ev
        .get_field::<matrix_sdk::ruma::OwnedUserId>("sender")
        .ok()
        .flatten()
        .map(|sender| sender.to_string());
    let Some((_peer, own_trusted, peer_trusted)) =
        cross_signed_devices(client, &own_user, &own_device, peer_device).await
    else {
        return;
    };
    let trust = match binding.role {
        Role::Source => TrustFacts {
            source: own_trusted,
            target: peer_trusted,
        },
        Role::Target => TrustFacts {
            source: peer_trusted,
            target: own_trusted,
        },
    };
    let auth = AdmissionAuth {
        own_user: &own_user,
        own_device: &own_device,
        sender_user: Some(&sender_user),
        sender_device: sender_device.as_deref(),
        envelope_sender: envelope_sender.as_deref(),
        encrypted: true,
    };
    let Some(admission) = registry()
        .lock()
        .ok()
        .and_then(|guard| guard.admit_current(bridge_id, &binding, &env, &auth, trust))
    else {
        return;
    };
    if !admission.emit {
        return;
    }
    if let Some(payload) = current_payload(timelines, lifecycle, &env) {
        enqueue(events, payload);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const USER: &str = "@me:example.org";
    const OWN_DEVICE: &str = "OWN";
    const HANDOFF_ID: &str = "00112233445566778899aabbccddeeff";
    const EPOCH: &str = "ffeeddccbbaa99887766554433221100";
    const ROOM: &str = "!call:example.org";
    const SLOT: &str = "m.call#room";

    fn stable(id: &str) -> WireMember {
        WireMember {
            protocol: Protocol::Stable4143,
            id: id.to_owned(),
            joined_at_ms: None,
        }
    }

    fn legacy(id: &str, joined: u64) -> WireMember {
        WireMember {
            protocol: Protocol::Legacy3401,
            id: id.to_owned(),
            joined_at_ms: Some(joined),
        }
    }

    fn binding(role: Role) -> Binding {
        let json = json!({
            "room_id": ROOM,
            "slot_id": SLOT,
            "role": role,
            "handoff_id": HANDOFF_ID,
            "source_device": "SOURCE",
            "target_device": "TARGET",
            "source_member": stable("source-instance"),
            "target_member": stable("target-instance"),
        });
        Binding::parse(&json.to_string()).expect("binding")
    }

    fn content(op: Op) -> Value {
        let mut value = json!({
            "v": 1,
            "op": op,
            "handoff_id": HANDOFF_ID,
            "room_id": ROOM,
            "slot_id": SLOT,
            "source_device": "SOURCE",
            "target_device": "TARGET",
            "source_member": stable("source-instance"),
            "target_member": stable("target-instance"),
        });
        match op {
            Op::Ready => {
                value["source_epoch"] = json!(EPOCH);
                value["previous_intent"] = json!({ "mic_enabled": true, "camera_enabled": false });
            }
            Op::Complete => {
                value["source_epoch"] = json!(EPOCH);
            }
            Op::Cancel | Op::Reject => {
                value["reason"] = json!("cancelled");
            }
            Op::Request => {}
        }
        value
    }

    fn envelope(op: Op) -> Envelope {
        decode(&content(op)).expect("valid envelope")
    }

    fn auth<'a>(own_device: &'a str, sender_device: Option<&'a str>) -> AdmissionAuth<'a> {
        AdmissionAuth {
            own_user: USER,
            own_device,
            sender_user: Some(USER),
            sender_device,
            envelope_sender: Some(USER),
            encrypted: true,
        }
    }

    fn source_auth<'a>(sender_device: Option<&'a str>) -> AdmissionAuth<'a> {
        auth("SOURCE", sender_device)
    }

    fn target_auth<'a>(sender_device: Option<&'a str>) -> AdmissionAuth<'a> {
        auth("TARGET", sender_device)
    }

    fn trusted() -> TrustFacts {
        TrustFacts {
            source: true,
            target: true,
        }
    }

    fn as_source() -> (Binding, Envelope) {
        (binding(Role::Source), envelope(Op::Request))
    }

    fn as_target() -> (Binding, Envelope) {
        (binding(Role::Target), envelope(Op::Ready))
    }

    #[test]
    fn handoff_schema_accepts_each_operation_and_rejects_unknown_fields() {
        for op in [Op::Request, Op::Ready, Op::Complete, Op::Cancel, Op::Reject] {
            let env = envelope(op);
            assert_eq!(env.op, op);
            let serialized = env.to_value();
            for field in ["key", "token", "jwt", "sdp", "media_key"] {
                assert!(
                    !serialized.as_object().expect("object").contains_key(field),
                    "handoff must never carry {field}"
                );
            }
        }
        let mut unknown = content(Op::Request);
        unknown["extra"] = json!("x");
        assert_eq!(decode(&unknown), Err(Reject::Malformed));
        let mut missing = content(Op::Request);
        missing.as_object_mut().expect("object").remove("room_id");
        assert_eq!(decode(&missing), Err(Reject::Malformed));
        let mut wrong_version = content(Op::Request);
        wrong_version["v"] = json!(2);
        assert_eq!(decode(&wrong_version), Err(Reject::Malformed));
    }

    #[test]
    fn handoff_schema_bounds_envelope_ids_enums_and_members() {
        let mut large = content(Op::Request);
        large["room_id"] = json!(format!("!{}", "a".repeat(MAX_DECODED)));
        assert_eq!(decode(&large), Err(Reject::TooLarge));
        for id in [
            "AABBCCDDEEFF00112233445566778899",
            "00112233445566778899aabbccddee",
            "00112233445566778899aabbccddeefg",
        ] {
            let mut value = content(Op::Request);
            value["handoff_id"] = json!(id);
            assert_eq!(decode(&value), Err(Reject::Malformed), "{id}");
        }
        let mut unknown_op = content(Op::Request);
        unknown_op["op"] = json!("steal");
        assert_eq!(decode(&unknown_op), Err(Reject::Malformed));
        let mut unknown_reason = content(Op::Reject);
        unknown_reason["reason"] = json!("because I said so");
        assert_eq!(decode(&unknown_reason), Err(Reject::Malformed));
        let mut long = content(Op::Request);
        long["slot_id"] = json!("s".repeat(MAX_SCALAR + 1));
        assert_eq!(decode(&long), Err(Reject::Malformed));
        let mut control = content(Op::Request);
        control["source_device"] = json!("SOURCE\n");
        assert_eq!(decode(&control), Err(Reject::Malformed));
        let mut self_target = content(Op::Request);
        self_target["target_device"] = json!("SOURCE");
        assert_eq!(decode(&self_target), Err(Reject::Malformed));
        let mut stable_joined = content(Op::Request);
        stable_joined["source_member"] =
            json!({ "protocol": "stable4143", "id": "x", "joined_at_ms": 5 });
        assert_eq!(decode(&stable_joined), Err(Reject::Malformed));
        let mut legacy_no_join = content(Op::Request);
        legacy_no_join["source_member"] = json!({ "protocol": "legacy3401", "id": "x" });
        assert_eq!(decode(&legacy_no_join), Err(Reject::Malformed));
        let mut ready_without_epoch = content(Op::Ready);
        ready_without_epoch
            .as_object_mut()
            .expect("object")
            .remove("source_epoch");
        assert_eq!(decode(&ready_without_epoch), Err(Reject::MissingEpoch));
        let mut request_with_reason = content(Op::Request);
        request_with_reason["reason"] = json!("timeout");
        assert_eq!(decode(&request_with_reason), Err(Reject::Malformed));
    }

    #[test]
    fn handoff_requires_olm_sender_metadata() {
        let env = envelope(Op::Request);
        let binding = binding(Role::Source);
        let no_crypto = AdmissionAuth {
            encrypted: false,
            ..source_auth(Some("TARGET"))
        };
        assert_eq!(
            binding.admit(&env, &no_crypto, trusted()),
            Err(Reject::Plaintext)
        );
        assert_eq!(
            binding.admit(&env, &source_auth(None), trusted()),
            Err(Reject::NoSenderDevice)
        );
        let mut other = source_auth(Some("TARGET"));
        other.sender_user = Some("@other:example.org");
        other.envelope_sender = Some("@other:example.org");
        assert_eq!(
            binding.admit(&env, &other, trusted()),
            Err(Reject::OtherUser)
        );
        let mut mismatch = source_auth(Some("TARGET"));
        mismatch.envelope_sender = Some("@spoofed:example.org");
        assert_eq!(
            binding.admit(&env, &mismatch, trusted()),
            Err(Reject::SenderMismatch)
        );
        assert_eq!(
            binding.admit(&env, &source_auth(Some("THIRD")), trusted()),
            Err(Reject::WrongDevice)
        );
    }

    #[test]
    fn handoff_requires_the_exact_current_member_instance() {
        let binding = binding(Role::Source);
        let mut stale = envelope(Op::Request);
        stale.source_member = legacy("source-instance", 17);
        assert_eq!(
            binding.admit(&stale, &source_auth(Some("TARGET")), trusted()),
            Err(Reject::StaleInstance)
        );
        let mut old_handoff = envelope(Op::Request);
        old_handoff.handoff_id = "11112222333344445555666677778888".to_owned();
        assert_eq!(
            binding.admit(&old_handoff, &source_auth(Some("TARGET")), trusted()),
            Err(Reject::NoOperation)
        );
        assert_eq!(
            binding.admit(
                &envelope(Op::Request),
                &source_auth(Some("TARGET")),
                trusted()
            ),
            Ok(Admission { emit: true })
        );
        let mut competing = envelope(Op::Request);
        competing.handoff_id = "11112222333344445555666677778888".to_owned();
        assert_eq!(
            binding.admit(&competing, &source_auth(Some("TARGET")), trusted()),
            Err(Reject::Busy)
        );
    }

    #[test]
    fn handoff_direction_is_bound_to_the_authenticated_endpoints() {
        let source_binding = binding(Role::Source);
        assert_eq!(
            source_binding.admit(
                &envelope(Op::Ready),
                &source_auth(Some("TARGET")),
                trusted()
            ),
            Err(Reject::WrongDirection)
        );
        assert_eq!(
            source_binding.admit(
                &envelope(Op::Reject),
                &source_auth(Some("TARGET")),
                trusted()
            ),
            Err(Reject::WrongDirection)
        );
        assert_eq!(
            source_binding.admit(
                &envelope(Op::Request),
                &source_auth(Some("THIRD")),
                trusted()
            ),
            Err(Reject::WrongDevice)
        );
        let target_binding = binding(Role::Target);
        assert_eq!(
            target_binding.admit(
                &envelope(Op::Request),
                &target_auth(Some("SOURCE")),
                trusted()
            ),
            Err(Reject::WrongDirection)
        );
        assert_eq!(
            target_binding.admit(
                &envelope(Op::Complete),
                &target_auth(Some("SOURCE")),
                trusted()
            ),
            Err(Reject::WrongDirection)
        );
        let cancel = envelope(Op::Cancel);
        assert_eq!(
            source_binding.admit(&cancel, &source_auth(Some("TARGET")), trusted()),
            Ok(Admission { emit: false })
        );
        let mut target_waiting = binding(Role::Target);
        assert_eq!(
            target_waiting.commit_outbound(&envelope(Op::Request)),
            Ok(())
        );
        assert_eq!(
            target_waiting.admit(&cancel, &target_auth(Some("SOURCE")), trusted()),
            Ok(Admission { emit: true })
        );
    }

    #[test]
    fn handoff_rechecks_cross_signing_for_each_message() {
        let binding = binding(Role::Source);
        let env = envelope(Op::Request);
        let auth = source_auth(Some("TARGET"));
        let unsigned_target = TrustFacts {
            source: true,
            target: false,
        };
        assert_eq!(
            binding.admit(&env, &auth, unsigned_target),
            Err(Reject::Untrusted)
        );
        let unsigned_source = TrustFacts {
            source: false,
            target: true,
        };
        assert_eq!(
            binding.admit(&env, &auth, unsigned_source),
            Err(Reject::Untrusted)
        );
        assert_eq!(
            binding.admit(&env, &auth, trusted()),
            Ok(Admission { emit: true })
        );
        let mut complete = envelope(Op::Complete);
        complete.source_epoch = Some(EPOCH.to_owned());
        assert_eq!(
            binding.admit(&complete, &auth, unsigned_target),
            Err(Reject::Untrusted),
            "a revoked device cannot complete the operation"
        );
    }

    #[test]
    fn handoff_admits_request_ready_and_complete_once() {
        let source_binding = binding(Role::Source);
        let src_auth = source_auth(Some("TARGET"));
        assert_eq!(
            source_binding.admit(&envelope(Op::Request), &src_auth, trusted()),
            Ok(Admission { emit: true })
        );
        assert_eq!(
            source_binding.admit(&envelope(Op::Request), &src_auth, trusted()),
            Ok(Admission { emit: true }),
            "a duplicate request may be answered again"
        );
        let ready = envelope(Op::Ready);
        assert_eq!(source_binding.commit_outbound(&ready), Ok(()));
        assert_eq!(
            source_binding.admit(&envelope(Op::Request), &src_auth, trusted()),
            Ok(Admission { emit: true }),
            "a duplicate request in PausedCommitted may be answered with the same ready"
        );
        assert_eq!(
            source_binding.admit(&envelope(Op::Complete), &src_auth, trusted()),
            Ok(Admission { emit: true })
        );
        assert_eq!(
            source_binding.admit(&envelope(Op::Complete), &src_auth, trusted()),
            Ok(Admission { emit: false }),
            "a duplicate complete cannot tear down twice"
        );

        let target_binding = binding(Role::Target);
        let tgt_auth = target_auth(Some("SOURCE"));
        assert_eq!(
            target_binding.commit_outbound(&envelope(Op::Request)),
            Ok(())
        );
        assert_eq!(
            target_binding.admit(&envelope(Op::Ready), &tgt_auth, trusted()),
            Ok(Admission { emit: true })
        );
        assert_eq!(
            target_binding.admit(&envelope(Op::Ready), &tgt_auth, trusted()),
            Ok(Admission { emit: false }),
            "a duplicate ready cannot activate twice"
        );
        assert_eq!(
            target_binding.commit_outbound(&envelope(Op::Complete)),
            Ok(())
        );
    }

    #[test]
    fn handoff_rejects_a_wrong_epoch_and_out_of_order_operations() {
        let source_binding = binding(Role::Source);
        let src_auth = source_auth(Some("TARGET"));
        assert_eq!(
            source_binding.admit(&envelope(Op::Complete), &src_auth, trusted()),
            Err(Reject::NotReady)
        );
        source_binding
            .admit(&envelope(Op::Request), &src_auth, trusted())
            .expect("request");
        source_binding
            .commit_outbound(&envelope(Op::Ready))
            .expect("ready");
        let mut wrong_epoch = envelope(Op::Complete);
        wrong_epoch.source_epoch = Some("00000000000000000000000000000000".to_owned());
        assert_eq!(
            source_binding.admit(&wrong_epoch, &src_auth, trusted()),
            Err(Reject::EpochMismatch)
        );
        assert_eq!(
            source_binding.commit_outbound(&envelope(Op::Complete)),
            Err(Reject::WrongDirection)
        );
    }

    #[test]
    fn handoff_outbound_targets_exactly_one_authenticated_device() {
        let target = binding(Role::Target);
        let request = envelope(Op::Request);
        let plan = outbound_plan(&request, &target, USER, "TARGET").expect("plan");
        assert_eq!(plan.device, "SOURCE");
        assert_eq!(plan.user, USER);
        assert_eq!(plan.op, Op::Request);
        assert_eq!(
            outbound_plan(&request, &target, USER, OWN_DEVICE),
            Err(Reject::WrongDevice)
        );
        let source = binding(Role::Source);
        let mut ready = envelope(Op::Ready);
        ready.source_device = "SOURCE".to_owned();
        ready.target_device = "TARGET".to_owned();
        let plan = outbound_plan(&ready, &source, USER, "SOURCE").expect("ready plan");
        assert_eq!(plan.device, "TARGET");
        assert_eq!(
            outbound_plan(&envelope(Op::Complete), &source, USER, "SOURCE"),
            Err(Reject::WrongDirection)
        );
        let mut wrong_claim = envelope(Op::Request);
        wrong_claim.target_device = "THIRD".to_owned();
        assert_eq!(
            outbound_plan(&wrong_claim, &target, USER, "TARGET"),
            Err(Reject::StaleInstance)
        );
    }

    #[test]
    fn handoff_tombstones_bound_replays_and_expire() {
        let now = Instant::now();
        let mut registry = Registry::default();
        let bridge = 7;
        registry
            .begin(bridge, &binding_json(Role::Source), now)
            .expect("begin");
        registry.finish(bridge, HANDOFF_ID, now);
        assert_eq!(
            registry.begin(bridge, &binding_json(Role::Source), now),
            Err("replayed handoff".to_owned())
        );
        let mut next = binding(Role::Source);
        next.handoff_id = "11112222333344445555666677778888".to_owned();
        let next_json = binding_json_for(&next);
        registry
            .begin(bridge, &next_json, now)
            .expect("new operation");
        for index in 0..MAX_TOMBSTONES {
            let id = format!("{index:032x}");
            registry.finish(bridge, &id, now);
        }
        assert_eq!(registry.tombstone_count(bridge, now), MAX_TOMBSTONES);
        registry.finish(bridge, HANDOFF_ID, now);
        assert_eq!(registry.tombstone_count(bridge, now), MAX_TOMBSTONES);
        assert_eq!(
            registry.begin(bridge, &binding_json(Role::Source), now + TOMBSTONE_TTL),
            Ok(()),
            "an expired tombstone no longer blocks a new operation"
        );
    }

    fn binding_json(role: Role) -> String {
        let binding = binding(role);
        binding_json_for(&binding)
    }

    fn binding_json_for(binding: &Binding) -> String {
        json!({
            "room_id": binding.room_id,
            "slot_id": binding.slot_id,
            "role": binding.role,
            "handoff_id": binding.handoff_id,
            "source_device": binding.source_device,
            "target_device": binding.target_device,
            "source_member": binding.source_member,
            "target_member": binding.target_member,
        })
        .to_string()
    }

    #[test]
    fn handoff_late_generation_cannot_control_a_new_call() {
        let now = Instant::now();
        let mut registry = Registry::default();
        let bridge = 11;
        registry
            .begin(bridge, &binding_json(Role::Source), now)
            .expect("first call");
        let old = registry.current(bridge).expect("first binding");
        let mut next = binding(Role::Source);
        next.handoff_id = "11112222333344445555666677778888".to_owned();
        next.source_member = stable("next-source");
        next.target_member = stable("next-target");
        registry
            .begin(bridge, &binding_json_for(&next), now)
            .expect("new call");
        assert_eq!(
            registry.begin(bridge, &binding_json(Role::Source), now),
            Err("replayed handoff".to_owned()),
            "the displaced binding is tombstoned when replaced"
        );
        let auth = source_auth(Some("TARGET"));
        assert!(
            registry
                .admit_current(bridge, &old, &envelope(Op::Request), &auth, trusted())
                .is_none(),
            "an event for the previous generation cannot reach the new call"
        );
        assert!(
            !registry.commit_current(bridge, &old, &envelope(Op::Ready)),
            "an outbound result for the previous generation is stale too"
        );
        let current = registry.current(bridge).expect("current binding");
        let mut late = envelope(Op::Request);
        late.handoff_id = next.handoff_id.clone();
        late.source_member = stable("next-source");
        late.target_member = stable("next-target");
        assert_eq!(
            registry.admit_current(bridge, &current, &late, &auth, trusted()),
            Some(Admission { emit: true })
        );
    }

    #[test]
    fn handoff_sdk_olm_roundtrip_uses_the_normal_encryption_path() {
        use matrix_sdk::deserialized_responses::ProcessedToDeviceEvent;
        use matrix_sdk::ruma::api::client::sync::sync_events::DeviceLists;
        use matrix_sdk::ruma::events::AnyToDeviceEvent;
        use matrix_sdk::ruma::{device_id, OwnedUserId};
        use matrix_sdk_base::crypto::store::types::Changes;
        use matrix_sdk_base::crypto::store::{CryptoStore, MemoryStore};
        use matrix_sdk_base::crypto::{
            Account, DecryptionSettings, DeviceData, EncryptionSyncChanges, LocalTrust, OlmMachine,
            TrustRequirement,
        };
        use std::collections::BTreeMap;

        struct Machine {
            machine: OlmMachine,
            store: Arc<MemoryStore>,
            user_id: OwnedUserId,
            device_id: matrix_sdk::ruma::OwnedDeviceId,
        }

        impl Machine {
            async fn new(user: &str, device: &str) -> Self {
                let user_id = OwnedUserId::try_from(user).expect("user");
                let device_id = matrix_sdk::ruma::OwnedDeviceId::from(device);
                let store = Arc::new(MemoryStore::new());
                let machine =
                    OlmMachine::with_store(&user_id, &device_id, Arc::clone(&store), None)
                        .await
                        .expect("olm machine");
                Self {
                    machine,
                    store,
                    user_id,
                    device_id,
                }
            }

            async fn account(&self) -> Account {
                self.store
                    .load_account()
                    .await
                    .expect("store")
                    .expect("account")
            }

            async fn learn(&self, other: &Self) {
                let account = other.account().await;
                let device = DeviceData::from_account(&account);
                self.store
                    .save_changes(Changes {
                        devices: matrix_sdk_base::crypto::store::types::DeviceChanges {
                            new: vec![device],
                            ..Default::default()
                        },
                        ..Default::default()
                    })
                    .await
                    .expect("device stored");
                self.machine
                    .get_device(&other.user_id, &other.device_id, None)
                    .await
                    .expect("store")
                    .expect("device")
                    .set_local_trust(LocalTrust::Verified)
                    .await
                    .expect("trust");
            }
        }

        async fn link(sender: &Machine, receiver: &Machine) {
            let mut sender_account = sender.account().await;
            let mut receiver_account = receiver.account().await;
            let (sender_session, receiver_session) = sender_account
                .create_session_for_test_helper(&mut receiver_account)
                .await;
            sender
                .store
                .save_changes(Changes {
                    sessions: vec![sender_session],
                    ..Default::default()
                })
                .await
                .expect("sender session");
            receiver
                .store
                .save_changes(Changes {
                    sessions: vec![receiver_session],
                    ..Default::default()
                })
                .await
                .expect("receiver session");
        }

        async fn deliver(
            machine: &Machine,
            events: Vec<Raw<AnyToDeviceEvent>>,
        ) -> Vec<ProcessedToDeviceEvent> {
            let changed = DeviceLists::default();
            let counts: BTreeMap<matrix_sdk::ruma::OneTimeKeyAlgorithm, matrix_sdk::ruma::UInt> =
                BTreeMap::new();
            machine
                .machine
                .receive_sync_changes(
                    EncryptionSyncChanges {
                        to_device_events: events,
                        changed_devices: &changed,
                        one_time_keys_counts: &counts,
                        unused_fallback_keys: None,
                        next_batch_token: None,
                    },
                    &DecryptionSettings {
                        sender_device_trust_requirement: TrustRequirement::Untrusted,
                    },
                )
                .await
                .expect("sync changes")
                .0
        }

        fn raw_value<T>(raw: &Raw<T>) -> Value {
            serde_json::from_str(raw.json().get()).expect("raw json")
        }

        fn encrypted_event<T: Serialize>(
            sender: &UserId,
            content: &Raw<T>,
        ) -> Raw<AnyToDeviceEvent> {
            Raw::from_json_string(
                json!({
                    "sender": sender,
                    "type": "m.room.encrypted",
                    "content": raw_value(content),
                })
                .to_string(),
            )
            .expect("encrypted event")
        }

        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        runtime.block_on(async {
            let source = Machine::new(USER, "SOURCE").await;
            let target = Machine::new(USER, "TARGET").await;
            source.learn(&target).await;
            target.learn(&source).await;
            link(&target, &source).await;

            let content = content(Op::Request);
            let device = target
                .machine
                .get_device(&source.user_id, &source.device_id, None)
                .await
                .expect("store")
                .expect("source device");
            let encrypted = device
                .encrypt_event_raw(EVENT_TYPE, &content, CollectStrategy::AllDevices)
                .await
                .expect("olm content");
            let processed =
                deliver(&source, vec![encrypted_event(&target.user_id, &encrypted)]).await;
            let ProcessedToDeviceEvent::Decrypted {
                raw,
                encryption_info,
            } = &processed[0]
            else {
                panic!("the SDK did not decrypt the handoff envelope: {processed:?}");
            };
            assert_eq!(
                encryption_info.sender_device.as_deref(),
                Some(device_id!("TARGET"))
            );
            assert_eq!(encryption_info.sender, target.user_id);
            let decrypted = raw_value(raw);
            assert_eq!(decrypted["type"], EVENT_TYPE);
            assert_eq!(decrypted["sender"], target.user_id.to_string());
            let auth = AdmissionAuth {
                own_user: USER,
                own_device: "SOURCE",
                sender_user: Some(target.user_id.as_str()),
                sender_device: encryption_info
                    .sender_device
                    .as_ref()
                    .map(|device| device.as_str()),
                envelope_sender: Some(decrypted["sender"].as_str().expect("sender")),
                encrypted: true,
            };
            let binding = binding(Role::Source);
            assert_eq!(
                binding.admit(&envelope(Op::Request), &auth, trusted()),
                Ok(Admission { emit: true })
            );

            let plaintext = Raw::from_json_string(
                json!({
                    "sender": target.user_id,
                    "type": EVENT_TYPE,
                    "content": content,
                })
                .to_string(),
            )
            .expect("plaintext event");
            let processed = deliver(&source, vec![plaintext]).await;
            assert!(matches!(processed[0], ProcessedToDeviceEvent::PlainText(_)));
            let plain_auth = AdmissionAuth {
                encrypted: false,
                ..auth
            };
            assert_eq!(
                binding.admit(&envelope(Op::Request), &plain_auth, trusted()),
                Err(Reject::Plaintext),
                "a plaintext mock can never satisfy the success case"
            );
        });
    }

    #[test]
    fn handoff_lifecycle_advance_suppresses_the_emission() {
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let timelines = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
        let captured = timelines.lifecycle();
        let env = envelope(Op::Request);
        let payload = current_payload(&timelines, captured, &env).expect("current");
        assert_eq!(payload["lifecycle"], captured);
        timelines.advance_lifecycle();
        assert!(
            current_payload(&timelines, captured, &env).is_none(),
            "a lifecycle captured before processing must not emit after it advances"
        );
        assert_eq!(timelines.lifecycle(), captured + 1);
    }

    #[test]
    fn handoff_raw_content_bound_rejects_whitespace_padding() {
        let compact = envelope(Op::Request).to_value().to_string();
        let padded = compact.replace(',', &format!(",{}", " ".repeat(400)));
        assert!(
            padded.len() > MAX_DECODED,
            "padding pushes the raw content over the cap"
        );
        assert_eq!(decode_raw_content(&padded), Err(Reject::TooLarge));
        let parsed: Value = serde_json::from_str(&padded).expect("still valid json");
        assert!(
            decode(&parsed).is_ok(),
            "the canonical form is small, so only the raw bound can reject this"
        );
        assert!(decode_raw_content(&compact).is_ok());
    }

    #[test]
    fn handoff_sdk_handler_and_send_use_the_mock_server_seams() {
        use matrix_sdk::ruma::{device_id, user_id};
        use matrix_sdk::test_utils::mocks::encryption::PendingToDeviceMessages;
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use std::collections::BTreeMap;
        use std::sync::Mutex as StdMutex;

        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            server.mock_crypto_endpoints_preset().await;
            let user = user_id!("@me:example.org");
            let src = server
                .client_builder_for_crypto_end_to_end(user, device_id!("SOURCE"))
                .build()
                .await;
            let tgt = server
                .client_builder_for_crypto_end_to_end(user, device_id!("TARGET"))
                .build()
                .await;
            for client in [&src, &tgt] {
                client.update_tracked_users_for_testing([&*user]).await;
                client
                    .encryption()
                    .wait_for_e2ee_initialization_tasks()
                    .await;
            }
            for client in [&src, &tgt] {
                server.mock_sync().ok_and_run(client, |_| {}).await;
            }
            tgt.encryption()
                .bootstrap_cross_signing(None)
                .await
                .expect("bootstrap the owner identity");
            if let Ok(Some(identity)) = tgt.encryption().get_user_identity(user).await {
                let _ = identity.verify().await;
            }
            for client in [&src, &tgt, &src, &tgt] {
                server
                    .mock_sync()
                    .ok_and_run(client, |builder| {
                        builder.add_change_device(user);
                    })
                    .await;
            }
            let _ = tgt.encryption().request_user_identity(user).await;
            let src_device = tgt
                .encryption()
                .get_device(user, device_id!("SOURCE"))
                .await
                .expect("store")
                .expect("source device known to the target");
            src_device.verify().await.expect("sign the source device");
            for client in [&tgt, &src] {
                server
                    .mock_sync()
                    .ok_and_run(client, |builder| {
                        builder.add_change_device(user);
                    })
                    .await;
            }
            let _ = tgt.encryption().request_user_identity(user).await;
            let _ = src.encryption().request_user_identity(user).await;
            let (_, src_own, src_peer) =
                cross_signed_devices(&src, user.as_str(), "SOURCE", "TARGET")
                    .await
                    .expect("source devices");
            assert!(
                src_own && src_peer,
                "fixture: the source store cross-signs both devices"
            );
            let (_, tgt_own, tgt_peer) =
                cross_signed_devices(&tgt, user.as_str(), "TARGET", "SOURCE")
                    .await
                    .expect("target devices");
            assert!(
                tgt_own && tgt_peer,
                "fixture: the target store cross-signs both devices"
            );

            // Receive through the production handler on the source client.
            let events = Arc::new(Mutex::new(VecDeque::new()));
            let timelines = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
            const HANDLER_BRIDGE: u64 = 424_242;
            super::begin(HANDLER_BRIDGE, &binding_json(Role::Source)).expect("arm source");
            let _guards = register_handoff_handlers(&src, &events, &timelines, HANDLER_BRIDGE);

            // Receive leg: a manual SDK Olm send from the target, captured and
            // synced back so the production handler must emit call_handoff.
            let src_device_on_tgt = tgt
                .encryption()
                .get_device(user, device_id!("SOURCE"))
                .await
                .expect("store")
                .expect("source device known to the target");
            assert!(
                src_device_on_tgt.is_verified_with_cross_signing(),
                "fixture: the source device is verified with cross-signing on the target"
            );
            {
                use std::ops::Deref as _;
                let machine_guard = tgt.olm_machine_for_testing().await;
                let machine = machine_guard.as_ref().expect("olm machine");
                tgt.claim_one_time_keys([user])
                    .await
                    .expect("claim one-time keys");
                let base_device = src_device_on_tgt.deref().clone();
                let (requests, withheld) = machine
                    .encrypt_content_for_devices(
                        vec![base_device],
                        EVENT_TYPE,
                        &content(Op::Request),
                        CollectStrategy::IdentityBasedStrategy,
                    )
                    .await
                    .expect("encrypt content for devices");
                assert!(
                    withheld.is_empty(),
                    "withheld: {withheld:?} after {} request(s)",
                    requests.len()
                );
            }
            let raw = Raw::new(&content(Op::Request))
                .expect("raw content")
                .cast_unchecked::<AnyToDeviceEventContent>();
            let delivery = server.mock_capture_put_to_device_then_sync_back(user, &src);
            let failures = tgt
                .encryption()
                .encrypt_and_send_raw_to_device(
                    vec![&src_device_on_tgt],
                    EVENT_TYPE,
                    raw,
                    CollectStrategy::IdentityBasedStrategy,
                )
                .await
                .expect("manual olm send");
            assert!(failures.is_empty(), "manual send failures: {failures:?}");
            delivery.await;
            let deadline = tokio::time::Instant::now() + Duration::from_secs(15);
            let emitted = loop {
                let found = events
                    .lock()
                    .expect("handler events")
                    .iter()
                    .filter_map(|raw| serde_json::from_str::<Value>(raw).ok())
                    .find(|value| value["type"] == "call_handoff");
                if found.is_some() {
                    break found;
                }
                assert!(
                    tokio::time::Instant::now() < deadline,
                    "the handler never emitted call_handoff"
                );
                tokio::time::sleep(Duration::from_millis(25)).await;
            }
            .expect("emitted payload");
            assert_eq!(emitted["op"], "request");
            assert_eq!(emitted["handoff_id"], HANDOFF_ID);
            assert_eq!(emitted["room_id"], ROOM);

            // Send through the production seam from the target client.
            let bridge = crate::RustClient::new(std::path::PathBuf::new()).expect("bridge");
            *bridge.client.lock().expect("client slot") = Some(tgt.clone());
            super::begin(bridge.bridge_id, &binding_json(Role::Target)).expect("arm target");
            let queue: Arc<StdMutex<PendingToDeviceMessages>> =
                Arc::new(StdMutex::new(BTreeMap::new()));
            let _capture = server
                .capture_put_to_device_traffic(user, Arc::clone(&queue))
                .await;
            send(&bridge, &content(Op::Request).to_string(), 42).expect("send queued");

            let deadline = tokio::time::Instant::now() + Duration::from_secs(15);
            loop {
                let seen: Vec<Value> = bridge
                    .events
                    .lock()
                    .expect("bridge events")
                    .iter()
                    .filter_map(|raw| serde_json::from_str::<Value>(raw).ok())
                    .collect();
                if let Some(sent) = seen
                    .iter()
                    .find(|value| value["type"] == "call_handoff_sent" && value["op_id"] == 42)
                {
                    assert_eq!(sent["ok"], true, "the send outcome: {sent}");
                    break;
                }
                assert!(
                    tokio::time::Instant::now() < deadline,
                    "the send never reported; bridge events so far: {seen:?}"
                );
                tokio::time::sleep(Duration::from_millis(25)).await;
            }
            {
                let pending = queue.lock().expect("capture queue");
                let devices = pending.get(user).expect("traffic for the account");
                let only: Vec<_> = devices.keys().cloned().collect();
                assert_eq!(only.len(), 1, "exactly one recipient device: {only:?}");
                assert_eq!(only[0].as_str(), "SOURCE");
                assert_eq!(devices[&only[0]].len(), 1);
            }
        });
    }

    #[test]
    fn handoff_sdk_cross_signing_is_required_and_revocable() {
        use matrix_sdk::ruma::api::client::keys::get_keys;
        use matrix_sdk::ruma::{device_id, TransactionId};
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use matrix_sdk_base::crypto::OlmMachine;
        use std::collections::BTreeMap;

        let cross = |key: Option<matrix_sdk_base::crypto::types::CrossSigningKey>| {
            Raw::from_json_string(serde_json::to_string(&key.expect("key")).expect("cross key"))
                .expect("raw")
        };

        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server
                .client_builder()
                .on_builder(|builder| {
                    builder.with_encryption_settings(crate::encryption_settings())
                })
                .build()
                .await;
            client
                .encryption()
                .wait_for_e2ee_initialization_tasks()
                .await;
            let user = client.user_id().expect("logged in").to_owned();
            let other_id = device_id!("PEER");
            let other = OlmMachine::new(&user, other_id).await;
            let bootstrap = other
                .bootstrap_cross_signing(false)
                .await
                .expect("bootstrap");
            let keys = bootstrap.upload_signing_keys_req;
            let device = other
                .get_device(&user, other_id, None)
                .await
                .expect("store")
                .expect("device");
            let signed = device.verify().await.expect("signed by the owner");
            let signed_keys = serde_json::to_value(&signed.signed_keys).expect("signed keys");
            let signatures =
                signed_keys[user.as_str()][other_id.as_str()]["signatures"][user.as_str()].clone();
            let unsigned_json = serde_json::to_value(device.as_device_keys()).expect("device");
            let mut signed_json = unsigned_json.clone();
            for (key_id, signature) in signatures.as_object().expect("signatures") {
                signed_json["signatures"][user.as_str()][key_id] = signature.clone();
            }
            let keys_response = |device_json: String| {
                let mut response = get_keys::v3::Response::new();
                response.device_keys.insert(
                    user.clone(),
                    BTreeMap::from([(
                        other_id.to_owned(),
                        Raw::from_json_string(device_json).expect("device raw"),
                    )]),
                );
                response
                    .master_keys
                    .insert(user.clone(), cross(keys.master_key.clone()));
                response
                    .self_signing_keys
                    .insert(user.clone(), cross(keys.self_signing_key.clone()));
                response
                    .user_signing_keys
                    .insert(user.clone(), cross(keys.user_signing_key.clone()));
                response
            };
            let machine = client.olm_machine_for_testing().await;
            machine
                .as_ref()
                .expect("olm machine")
                .mark_request_as_sent(
                    &TransactionId::new(),
                    &keys_response(signed_json.to_string()),
                )
                .await
                .expect("signed keys accepted");
            let facts = cross_signed_devices(&client, user.as_str(), "OWN", "PEER")
                .await
                .expect("devices");
            assert!(facts.2, "the fixture device is signed by the account owner");

            machine
                .as_ref()
                .expect("olm machine")
                .mark_request_as_sent(
                    &TransactionId::new(),
                    &keys_response(unsigned_json.to_string()),
                )
                .await
                .expect("unsigned keys accepted");
            let facts = cross_signed_devices(&client, user.as_str(), "OWN", "PEER")
                .await
                .expect("devices");
            assert!(
                !facts.2,
                "revoking the cross-signature must fail the per-message trust recheck"
            );
        });
    }
}
