//! Closed send contract for collaborative document and shared playback
//! message-like events. Callers never supply a raw event type to the SDK.

#![allow(dead_code)]

use base64::Engine as _;
use matrix_sdk::ruma::{EventId, RoomId};
use serde_json::Value;

/// Serialized content including relation metadata.
pub(crate) const MAX_ENVELOPE_BYTES: usize = 60 * 1024;
const MAX_CHANGE_BYTES: usize = 32 * 1024;
const MAX_CHANGES: usize = 8;
const MAX_HEADS: usize = 256;
const MAX_TITLE_CHARS: usize = 120;
const MAX_LABEL_CHARS: usize = 80;
const MAX_PLAYBACK_MS: u64 = 4 * 60 * 60 * 1000;
const MAX_TRANSACTION_ID_BYTES: usize = 255;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ProductEventKind {
    Document,
    DocumentChange,
    DocumentVersion,
    PlaybackSession,
    Playback,
}

impl ProductEventKind {
    pub(crate) const ALL: [Self; 5] = [
        Self::Document,
        Self::DocumentChange,
        Self::DocumentVersion,
        Self::PlaybackSession,
        Self::Playback,
    ];

    pub(crate) const fn event_type(self) -> &'static str {
        match self {
            Self::Document => "org.lightning.document",
            Self::DocumentChange => "org.lightning.document.change",
            Self::DocumentVersion => "org.lightning.document.version",
            Self::PlaybackSession => "org.lightning.playback.session",
            Self::Playback => "org.lightning.playback",
        }
    }

    pub(crate) fn from_event_type(event_type: &str) -> Result<Self, Refusal> {
        Self::ALL
            .into_iter()
            .find(|kind| kind.event_type() == event_type)
            .ok_or_else(|| {
                if is_state_event_type(event_type) {
                    Refusal::StateEvent
                } else {
                    Refusal::UnknownType
                }
            })
    }

    /// Documents are durable queue work; playback controls are time sensitive.
    pub(crate) const fn send_mode(self) -> SendMode {
        match self {
            Self::Document | Self::DocumentChange | Self::DocumentVersion => SendMode::DurableQueue,
            Self::PlaybackSession | Self::Playback => SendMode::Direct,
        }
    }

    fn validate(self, content: &Value) -> Result<(), Refusal> {
        let object = content.as_object().ok_or(Refusal::InvalidContent)?;
        match object.get("v").and_then(Value::as_u64) {
            Some(1) => {}
            _ => return Err(Refusal::UnsupportedVersion),
        }
        match self {
            Self::Document => {
                only_fields(
                    object,
                    &["v", "format", "doc_uuid", "title", "actor_nonce", "init"],
                )?;
                if object.get("format").and_then(Value::as_str) != Some("automerge-text-v1") {
                    return Err(Refusal::InvalidContent);
                }
                hex32(object, "doc_uuid")?;
                hex32(object, "actor_nonce")?;
                text(object, "title", MAX_TITLE_CHARS)?;
                let init = object
                    .get("init")
                    .and_then(Value::as_str)
                    .ok_or(Refusal::InvalidContent)?;
                if decode(init)?.is_empty() {
                    return Err(Refusal::InvalidContent);
                }
            }
            Self::DocumentChange => {
                only_fields(
                    object,
                    &["v", "doc_uuid", "actor_nonce", "changes", "m.relates_to"],
                )?;
                hex32(object, "doc_uuid")?;
                hex32(object, "actor_nonce")?;
                reference(object)?;
                let changes = object
                    .get("changes")
                    .and_then(Value::as_array)
                    .ok_or(Refusal::InvalidContent)?;
                if changes.is_empty() || changes.len() > MAX_CHANGES {
                    return Err(Refusal::InvalidContent);
                }
                let mut total = 0usize;
                for change in changes {
                    let change = change.as_str().ok_or(Refusal::InvalidContent)?;
                    let decoded = decode(change)?;
                    total = total.saturating_add(decoded.len());
                }
                if total > MAX_CHANGE_BYTES {
                    return Err(Refusal::InvalidContent);
                }
            }
            Self::DocumentVersion => {
                only_fields(object, &["v", "label", "heads", "m.relates_to"])?;
                text(object, "label", MAX_LABEL_CHARS)?;
                reference(object)?;
                let heads = object
                    .get("heads")
                    .and_then(Value::as_array)
                    .ok_or(Refusal::InvalidContent)?;
                if heads.len() > MAX_HEADS {
                    return Err(Refusal::InvalidContent);
                }
                for head in heads {
                    let head = head.as_str().ok_or(Refusal::InvalidContent)?;
                    if !is_lower_hex(head, 64) {
                        return Err(Refusal::InvalidContent);
                    }
                }
            }
            Self::PlaybackSession => {
                only_fields(
                    object,
                    &["v", "source_event_id", "source_revision", "max_duration_ms"],
                )?;
                event_id_field(object, "source_event_id")?;
                revision(object)?;
                let duration = object
                    .get("max_duration_ms")
                    .and_then(Value::as_u64)
                    .ok_or(Refusal::InvalidContent)?;
                if duration == 0 || duration > MAX_PLAYBACK_MS {
                    return Err(Refusal::InvalidContent);
                }
            }
            Self::Playback => validate_playback(object)?,
        }
        Ok(())
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum SendMode {
    /// Persisted by the SDK send queue; admission is not publication.
    DurableQueue,
    /// Bounded direct SDK send for time-sensitive playback.
    Direct,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Refusal {
    UnknownType,
    StateEvent,
    UnsupportedVersion,
    InvalidContent,
    InvalidRoomId,
    InvalidEventId,
    Oversized,
    NotJoined,
    MissingTransactionId,
    InvalidTransactionId,
    PlaintextInEncryptedRoom,
}

impl Refusal {
    pub(crate) const fn label(self) -> &'static str {
        match self {
            Self::UnknownType => "unknown_type",
            Self::StateEvent => "state_event",
            Self::UnsupportedVersion => "unsupported_version",
            Self::InvalidContent => "invalid_content",
            Self::InvalidRoomId => "invalid_room_id",
            Self::InvalidEventId => "invalid_event_id",
            Self::Oversized => "oversized",
            Self::NotJoined => "not_joined",
            Self::MissingTransactionId => "missing_transaction_id",
            Self::InvalidTransactionId => "invalid_transaction_id",
            Self::PlaintextInEncryptedRoom => "plaintext_in_encrypted_room",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct RoomFacts {
    pub(crate) joined: bool,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) struct SendPlan<'a> {
    pub(crate) kind: ProductEventKind,
    pub(crate) mode: SendMode,
    pub(crate) content: &'a Value,
    pub(crate) transaction_id: Option<&'a str>,
}

/// Validates an outgoing product event before any SDK queue or network effect.
pub(crate) fn plan<'a>(
    event_type: &str,
    room_id: &'a str,
    facts: RoomFacts,
    content: &'a Value,
    transaction_id: Option<&'a str>,
) -> Result<SendPlan<'a>, Refusal> {
    let kind = ProductEventKind::from_event_type(event_type)?;
    if RoomId::parse(room_id).is_err() {
        return Err(Refusal::InvalidRoomId);
    }
    if !facts.joined {
        return Err(Refusal::NotJoined);
    }
    let serialized = serde_json::to_vec(content).map_err(|_| Refusal::InvalidContent)?;
    if serialized.len() > MAX_ENVELOPE_BYTES {
        return Err(Refusal::Oversized);
    }
    kind.validate(content)?;
    let transaction_id = match kind.send_mode() {
        SendMode::DurableQueue => None,
        SendMode::Direct => Some(checked_transaction_id(transaction_id)?),
    };
    Ok(SendPlan {
        kind,
        mode: kind.send_mode(),
        content,
        transaction_id,
    })
}

/// A product event decrypted from the room timeline. A plaintext event in an
/// encrypted room must never reach these projections.
pub(crate) fn admit_incoming(
    event_type: &str,
    room_encrypted: bool,
    event_encrypted: bool,
    content: &Value,
) -> Result<ProductEventKind, Refusal> {
    let kind = ProductEventKind::from_event_type(event_type)?;
    if room_encrypted && !event_encrypted {
        return Err(Refusal::PlaintextInEncryptedRoom);
    }
    let serialized = serde_json::to_vec(content).map_err(|_| Refusal::InvalidContent)?;
    if serialized.len() > MAX_ENVELOPE_BYTES {
        return Err(Refusal::Oversized);
    }
    kind.validate(content)?;
    Ok(kind)
}

/// One validated incoming event, ready for the Qt product-event view. The
/// caller supplies only SDK-authenticated event facts and delivery provenance.
pub(crate) fn delivery_from_raw(
    event_type: &str,
    room_id: &str,
    raw_json: &str,
    room_encrypted: bool,
    event_encrypted: bool,
    from_history: bool,
) -> Result<Value, Refusal> {
    let raw: Value = serde_json::from_str(raw_json).map_err(|_| Refusal::InvalidContent)?;
    let object = raw.as_object().ok_or(Refusal::InvalidContent)?;
    let content = object
        .get("content")
        .cloned()
        .ok_or(Refusal::InvalidContent)?;
    let kind = admit_incoming(event_type, room_encrypted, event_encrypted, &content)?;
    let event_id = object
        .get("event_id")
        .and_then(Value::as_str)
        .ok_or(Refusal::InvalidEventId)?;
    EventId::parse(event_id).map_err(|_| Refusal::InvalidEventId)?;
    let sender = object
        .get("sender")
        .and_then(Value::as_str)
        .ok_or(Refusal::InvalidContent)?;
    let relation = content
        .get("m.relates_to")
        .and_then(Value::as_object)
        .and_then(|relation| relation.get("event_id"))
        .and_then(Value::as_str);
    let (document_id, session_id) = match kind {
        ProductEventKind::Document => (event_id, ""),
        ProductEventKind::DocumentChange | ProductEventKind::DocumentVersion => {
            (relation.unwrap_or(""), "")
        }
        ProductEventKind::PlaybackSession => ("", event_id),
        ProductEventKind::Playback => ("", relation.unwrap_or("")),
    };
    Ok(serde_json::json!({
        "type": "product_event",
        "kind": event_type,
        "room_id": room_id,
        "document_id": document_id,
        "session_id": session_id,
        "event_id": event_id,
        "sender": sender,
        "content": content,
        "encrypted": event_encrypted,
        "from_history": from_history,
    }))
}

fn is_state_event_type(event_type: &str) -> bool {
    (event_type.starts_with("m.room.") || event_type.starts_with("m.space."))
        && !matches!(
            event_type,
            "m.room.message" | "m.room.encrypted" | "m.room.reaction" | "m.room.redaction"
        )
}

fn validate_playback(object: &serde_json::Map<String, Value>) -> Result<(), Refusal> {
    let kind = object
        .get("kind")
        .and_then(Value::as_str)
        .ok_or(Refusal::InvalidContent)?;
    let common = ["v", "kind", "clock", "control_id", "source_revision"];
    let mut allowed = common.to_vec();
    match kind {
        "control" => {
            allowed.extend_from_slice(&["position_ms", "playing", "rate_milli", "m.relates_to"])
        }
        "sample" => {
            crate::playback::validate_sample_size(object)?;
            allowed.extend_from_slice(&[
                "position_ms", "playing", "sample_seq", "replies", "m.relates_to",
            ]);
        }
        "request_sample" => allowed.extend_from_slice(&["nonce", "m.relates_to"]),
        "end" => allowed.push("m.relates_to"),
        _ => return Err(Refusal::InvalidContent),
    }
    only_fields(object, &allowed)?;
    revision(object)?;
    reference(object)?;
    match kind {
        "control" => {
            stamp(object)?;
            position(object)?;
            object
                .get("playing")
                .and_then(Value::as_bool)
                .ok_or(Refusal::InvalidContent)?;
            if object.get("rate_milli").and_then(Value::as_u64) != Some(1000) {
                return Err(Refusal::InvalidContent);
            }
        }
        "sample" => {
            stamp(object)?;
            position(object)?;
            object
                .get("sample_seq")
                .and_then(Value::as_u64)
                .ok_or(Refusal::InvalidContent)?;
            object
                .get("playing")
                .and_then(Value::as_bool)
                .ok_or(Refusal::InvalidContent)?;
            crate::playback::sample_replies(object).map_err(|error| match error {
                crate::playback::PlaybackError::Schema(refusal) => refusal,
                _ => Refusal::InvalidContent,
            })?;
        }
        "request_sample" => {
            stamp(object)?;
            hex32(object, "nonce")?;
        }
        "end" => stamp(object)?,
        _ => return Err(Refusal::InvalidContent),
    }
    Ok(())
}

fn stamp(object: &serde_json::Map<String, Value>) -> Result<(), Refusal> {
    let clock = object
        .get("clock")
        .and_then(Value::as_u64)
        .ok_or(Refusal::InvalidContent)?;
    if !(1..=1_000_000).contains(&clock) {
        return Err(Refusal::InvalidContent);
    }
    hex32(object, "control_id")?;
    Ok(())
}

fn position(object: &serde_json::Map<String, Value>) -> Result<(), Refusal> {
    let value = object
        .get("position_ms")
        .and_then(Value::as_u64)
        .ok_or(Refusal::InvalidContent)?;
    if value > MAX_PLAYBACK_MS {
        return Err(Refusal::InvalidContent);
    }
    Ok(())
}

fn checked_transaction_id(value: Option<&str>) -> Result<&str, Refusal> {
    let value = value.ok_or(Refusal::MissingTransactionId)?;
    let valid = !value.is_empty()
        && value.len() <= MAX_TRANSACTION_ID_BYTES
        && value
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || matches!(byte, b'.' | b'-' | b'_'));
    valid.then_some(value).ok_or(Refusal::InvalidTransactionId)
}

fn revision(object: &serde_json::Map<String, Value>) -> Result<(), Refusal> {
    let value = object
        .get("source_revision")
        .and_then(Value::as_str)
        .ok_or(Refusal::InvalidContent)?;
    if !is_lower_hex(value, 64) {
        return Err(Refusal::InvalidContent);
    }
    Ok(())
}

fn hex32(object: &serde_json::Map<String, Value>, key: &str) -> Result<(), Refusal> {
    let value = object
        .get(key)
        .and_then(Value::as_str)
        .ok_or(Refusal::InvalidContent)?;
    if !is_lower_hex(value, 32) {
        return Err(Refusal::InvalidContent);
    }
    Ok(())
}

fn text<'a>(
    object: &'a serde_json::Map<String, Value>,
    key: &str,
    max_chars: usize,
) -> Result<&'a str, Refusal> {
    let value = object
        .get(key)
        .and_then(Value::as_str)
        .ok_or(Refusal::InvalidContent)?;
    if value.chars().count() > max_chars {
        return Err(Refusal::InvalidContent);
    }
    Ok(value)
}

fn event_id_field(object: &serde_json::Map<String, Value>, key: &str) -> Result<(), Refusal> {
    let value = object
        .get(key)
        .and_then(Value::as_str)
        .ok_or(Refusal::InvalidEventId)?;
    if EventId::parse(value).is_err() {
        return Err(Refusal::InvalidEventId);
    }
    Ok(())
}

fn only_fields(object: &serde_json::Map<String, Value>, allowed: &[&str]) -> Result<(), Refusal> {
    if object.keys().any(|key| !allowed.contains(&key.as_str())) {
        return Err(Refusal::InvalidContent);
    }
    Ok(())
}

fn reference(object: &serde_json::Map<String, Value>) -> Result<(), Refusal> {
    let relation = object
        .get("m.relates_to")
        .and_then(Value::as_object)
        .ok_or(Refusal::InvalidEventId)?;
    only_fields(relation, &["rel_type", "event_id"])?;
    if relation.get("rel_type").and_then(Value::as_str) != Some("m.reference") {
        return Err(Refusal::InvalidEventId);
    }
    event_id_field(relation, "event_id")
}

fn decode(value: &str) -> Result<Vec<u8>, Refusal> {
    base64::engine::general_purpose::STANDARD
        .decode(value)
        .map_err(|_| Refusal::InvalidContent)
}

fn is_lower_hex(value: &str, len: usize) -> bool {
    value.len() == len
        && value
            .bytes()
            .all(|byte| byte.is_ascii_digit() || (b'a'..=b'f').contains(&byte))
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    const ROOM: &str = "!docs:localhost";
    const DOC: &str = "$document:localhost";
    const HEX32: &str = "0123456789abcdef0123456789abcdef";
    const HEX64: &str = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const TXN: &str = "txn-0123456789abcdef0123456789abcdef";

    fn joined() -> RoomFacts {
        RoomFacts { joined: true }
    }

    fn content(kind: ProductEventKind) -> Value {
        match kind {
            ProductEventKind::Document => json!({
                "v": 1, "format": "automerge-text-v1", "doc_uuid": HEX32,
                "title": "Meeting notes", "actor_nonce": HEX32, "init": "AAAA",
            }),
            ProductEventKind::DocumentChange => json!({
                "v": 1, "doc_uuid": HEX32, "actor_nonce": HEX32, "changes": ["AAAA"],
                "m.relates_to": { "rel_type": "m.reference", "event_id": DOC },
            }),
            ProductEventKind::DocumentVersion => json!({
                "v": 1, "label": "Before review", "heads": [HEX64],
                "m.relates_to": { "rel_type": "m.reference", "event_id": DOC },
            }),
            ProductEventKind::PlaybackSession => json!({
                "v": 1, "source_event_id": "$media:localhost",
                "source_revision": HEX64, "max_duration_ms": 14_400_000,
            }),
            ProductEventKind::Playback => json!({
                "v": 1, "kind": "control", "clock": 7, "control_id": HEX32,
                "source_revision": HEX64, "position_ms": 42_000, "playing": true,
                "rate_milli": 1000,
                "m.relates_to": { "rel_type": "m.reference", "event_id": "$session:localhost" },
            }),
        }
    }

    #[test]
    fn the_five_allowed_types_are_exact() {
        let types: Vec<&str> = ProductEventKind::ALL
            .into_iter()
            .map(ProductEventKind::event_type)
            .collect();
        assert_eq!(
            types,
            [
                "org.lightning.document",
                "org.lightning.document.change",
                "org.lightning.document.version",
                "org.lightning.playback.session",
                "org.lightning.playback",
            ]
        );
        for kind in ProductEventKind::ALL {
            assert_eq!(
                ProductEventKind::from_event_type(kind.event_type()),
                Ok(kind)
            );
        }
    }

    #[test]
    fn each_allowed_schema_validates_and_selects_its_send_mode() {
        for kind in ProductEventKind::ALL {
            let value = content(kind);
            let plan = plan(kind.event_type(), ROOM, joined(), &value, Some(TXN))
                .unwrap_or_else(|refusal| panic!("{kind:?}: {}", refusal.label()));
            assert_eq!(plan.kind, kind);
            assert_eq!(plan.mode, kind.send_mode());
            assert_eq!(plan.content, &value);
        }
        for kind in [
            ProductEventKind::Document,
            ProductEventKind::DocumentChange,
            ProductEventKind::DocumentVersion,
        ] {
            assert_eq!(kind.send_mode(), SendMode::DurableQueue);
        }
        for kind in [
            ProductEventKind::PlaybackSession,
            ProductEventKind::Playback,
        ] {
            assert_eq!(kind.send_mode(), SendMode::Direct);
        }
    }

    #[test]
    fn an_unknown_schema_version_is_refused() {
        for kind in ProductEventKind::ALL {
            let mut value = content(kind);
            value["v"] = json!(2);
            assert_eq!(
                plan(kind.event_type(), ROOM, joined(), &value, Some(TXN)),
                Err(Refusal::UnsupportedVersion)
            );
        }
    }

    #[test]
    fn a_state_event_type_is_refused() {
        assert_eq!(
            plan(
                "m.room.encryption",
                ROOM,
                joined(),
                &content(ProductEventKind::Document),
                None
            ),
            Err(Refusal::StateEvent)
        );
        assert_eq!(
            plan(
                "m.room.name",
                ROOM,
                joined(),
                &content(ProductEventKind::Document),
                None
            ),
            Err(Refusal::StateEvent)
        );
    }

    #[test]
    fn an_arbitrary_event_type_is_refused() {
        assert_eq!(
            plan(
                "org.lightning.arbitrary",
                ROOM,
                joined(),
                &json!({"v": 1}),
                None
            ),
            Err(Refusal::UnknownType)
        );
        assert_eq!(
            plan("m.room.message", ROOM, joined(), &json!({"v": 1}), None),
            Err(Refusal::UnknownType)
        );
    }

    #[test]
    fn an_invalid_room_id_is_refused() {
        assert_eq!(
            plan(
                ProductEventKind::Document.event_type(),
                "not a room",
                joined(),
                &content(ProductEventKind::Document),
                None,
            ),
            Err(Refusal::InvalidRoomId)
        );
    }

    #[test]
    fn an_invalid_relation_or_source_event_id_is_refused() {
        let mut change = content(ProductEventKind::DocumentChange);
        change["m.relates_to"]["event_id"] = json!("not-an-event");
        assert_eq!(
            plan(
                ProductEventKind::DocumentChange.event_type(),
                ROOM,
                joined(),
                &change,
                None
            ),
            Err(Refusal::InvalidEventId)
        );
        let mut session = content(ProductEventKind::PlaybackSession);
        session["source_event_id"] = json!("not-an-event");
        assert_eq!(
            plan(
                ProductEventKind::PlaybackSession.event_type(),
                ROOM,
                joined(),
                &session,
                Some(TXN)
            ),
            Err(Refusal::InvalidEventId)
        );
    }

    #[test]
    fn a_sixty_kibibyte_plus_one_envelope_is_refused() {
        let mut value = content(ProductEventKind::Document);
        value["pad"] = json!("x".repeat(MAX_ENVELOPE_BYTES));
        assert!(serde_json::to_vec(&value).unwrap().len() > MAX_ENVELOPE_BYTES);
        assert_eq!(
            plan(
                ProductEventKind::Document.event_type(),
                ROOM,
                joined(),
                &value,
                None
            ),
            Err(Refusal::Oversized)
        );
    }

    #[test]
    fn a_document_batch_over_thirty_two_kibibytes_is_refused() {
        let mut value = content(ProductEventKind::DocumentChange);
        let big = base64::engine::general_purpose::STANDARD.encode(vec![0u8; 33 * 1024]);
        value["changes"] = json!([big]);
        assert_eq!(
            plan(
                ProductEventKind::DocumentChange.event_type(),
                ROOM,
                joined(),
                &value,
                None
            ),
            Err(Refusal::InvalidContent)
        );
    }

    #[test]
    fn a_missing_or_left_room_is_refused() {
        assert_eq!(
            plan(
                ProductEventKind::Document.event_type(),
                ROOM,
                RoomFacts { joined: false },
                &content(ProductEventKind::Document),
                None,
            ),
            Err(Refusal::NotJoined)
        );
    }

    #[test]
    fn a_direct_send_requires_a_bounded_transaction_id() {
        let playback = content(ProductEventKind::Playback);
        assert_eq!(
            plan(
                ProductEventKind::Playback.event_type(),
                ROOM,
                joined(),
                &playback,
                None
            ),
            Err(Refusal::MissingTransactionId)
        );
        assert_eq!(
            plan(
                ProductEventKind::Playback.event_type(),
                ROOM,
                joined(),
                &playback,
                Some("bad id")
            ),
            Err(Refusal::InvalidTransactionId)
        );
        assert_eq!(
            plan(
                ProductEventKind::Playback.event_type(),
                ROOM,
                joined(),
                &playback,
                Some(&"x".repeat(256))
            ),
            Err(Refusal::InvalidTransactionId)
        );
        let plan = plan(
            ProductEventKind::Playback.event_type(),
            ROOM,
            joined(),
            &playback,
            Some(TXN),
        )
        .unwrap();
        assert_eq!(plan.mode, SendMode::Direct);
        assert_eq!(plan.transaction_id, Some(TXN));
    }

    #[test]
    fn the_durable_queue_keeps_the_sdk_transaction_identity() {
        let value = content(ProductEventKind::Document);
        let plan = plan(
            ProductEventKind::Document.event_type(),
            ROOM,
            joined(),
            &value,
            Some(TXN),
        )
        .unwrap();
        assert_eq!(plan.mode, SendMode::DurableQueue);
        assert_eq!(plan.transaction_id, None);
    }

    #[test]
    fn an_encrypted_room_rejects_a_plaintext_projection() {
        for kind in ProductEventKind::ALL {
            let value = content(kind);
            assert_eq!(
                admit_incoming(kind.event_type(), true, false, &value),
                Err(Refusal::PlaintextInEncryptedRoom)
            );
            assert_eq!(
                admit_incoming(kind.event_type(), true, true, &value),
                Ok(kind)
            );
            assert_eq!(
                admit_incoming(kind.event_type(), false, false, &value),
                Ok(kind)
            );
        }
    }

    #[test]
    fn an_incoming_event_keeps_the_same_version_and_size_limits() {
        let mut value = content(ProductEventKind::DocumentChange);
        value["v"] = json!(2);
        assert_eq!(
            admit_incoming(
                ProductEventKind::DocumentChange.event_type(),
                true,
                true,
                &value
            ),
            Err(Refusal::UnsupportedVersion)
        );
        let mut value = content(ProductEventKind::Document);
        value["pad"] = json!("x".repeat(MAX_ENVELOPE_BYTES));
        assert_eq!(
            admit_incoming(
                ProductEventKind::Document.event_type(),
                false,
                false,
                &value
            ),
            Err(Refusal::Oversized)
        );
    }

    #[test]
    fn an_unauthorized_content_field_is_refused() {
        for kind in ProductEventKind::ALL {
            let mut value = content(kind);
            value["url"] = json!("https://example.org/raw");
            assert_eq!(
                plan(kind.event_type(), ROOM, joined(), &value, Some(TXN)),
                Err(Refusal::InvalidContent),
                "{kind:?} accepted a raw URL field"
            );
        }
        let mut change = content(ProductEventKind::DocumentChange);
        change["m.relates_to"]["url"] = json!("mxc://example.org/file");
        assert_eq!(
            plan(
                ProductEventKind::DocumentChange.event_type(),
                ROOM,
                joined(),
                &change,
                None,
            ),
            Err(Refusal::InvalidContent)
        );
    }

    #[test]
    fn the_envelope_limit_is_checked_before_binary_decoding() {
        let mut value = content(ProductEventKind::DocumentChange);
        value["changes"] = json!(["!".repeat(MAX_ENVELOPE_BYTES)]);
        assert!(serde_json::to_vec(&value).unwrap().len() > MAX_ENVELOPE_BYTES);
        assert_eq!(
            plan(
                ProductEventKind::DocumentChange.event_type(),
                ROOM,
                joined(),
                &value,
                None,
            ),
            Err(Refusal::Oversized),
            "an oversized invalid payload was decoded before the envelope check"
        );
    }

    fn raw_event(event_type: &str, event_id: &str, sender: &str, content: Value) -> String {
        json!({
            "type": event_type,
            "event_id": event_id,
            "sender": sender,
            "origin_server_ts": 1_700_000_000_000u64,
            "content": content,
        })
        .to_string()
    }

    #[test]
    fn a_live_control_reaches_the_view_with_its_source_identity() {
        let content = content(ProductEventKind::Playback);
        let raw = raw_event(
            ProductEventKind::Playback.event_type(),
            "$control:localhost",
            "@bob:localhost",
            content.clone(),
        );
        let delivery = delivery_from_raw(
            ProductEventKind::Playback.event_type(),
            ROOM,
            &raw,
            false,
            false,
            false,
        )
        .unwrap();
        assert_eq!(delivery["kind"], ProductEventKind::Playback.event_type());
        assert_eq!(delivery["room_id"], ROOM);
        assert_eq!(delivery["session_id"], "$session:localhost");
        assert_eq!(delivery["document_id"], "");
        assert_eq!(delivery["event_id"], "$control:localhost");
        assert_eq!(delivery["sender"], "@bob:localhost");
        assert_eq!(delivery["content"], content);
        assert_eq!(delivery["encrypted"], false);
        assert_eq!(delivery["from_history"], false);
    }

    #[test]
    fn a_plaintext_control_in_an_encrypted_room_is_not_delivered() {
        let content = content(ProductEventKind::Playback);
        let raw = raw_event(
            ProductEventKind::Playback.event_type(),
            "$injected:localhost",
            "@mallory:localhost",
            content.clone(),
        );
        assert_eq!(
            delivery_from_raw(
                ProductEventKind::Playback.event_type(),
                ROOM,
                &raw,
                true,
                false,
                false,
            ),
            Err(Refusal::PlaintextInEncryptedRoom)
        );
        let encrypted = delivery_from_raw(
            ProductEventKind::Playback.event_type(),
            ROOM,
            &raw,
            true,
            true,
            false,
        )
        .unwrap();
        assert_eq!(encrypted["encrypted"], true);
    }

    #[test]
    fn fetched_history_keeps_its_provenance_and_cannot_claim_liveness() {
        let content = content(ProductEventKind::Playback);
        let raw = raw_event(
            ProductEventKind::Playback.event_type(),
            "$old:localhost",
            "@bob:localhost",
            content,
        );
        let delivery = delivery_from_raw(
            ProductEventKind::Playback.event_type(),
            ROOM,
            &raw,
            false,
            false,
            true,
        )
        .unwrap();
        assert_eq!(delivery["from_history"], true);
    }

    #[test]
    fn a_document_change_reaches_its_root_identity_only() {
        let content = content(ProductEventKind::DocumentChange);
        let raw = raw_event(
            ProductEventKind::DocumentChange.event_type(),
            "$change:localhost",
            "@bob:localhost",
            content,
        );
        let delivery = delivery_from_raw(
            ProductEventKind::DocumentChange.event_type(),
            "!other:localhost",
            &raw,
            false,
            false,
            false,
        )
        .unwrap();
        assert_eq!(delivery["document_id"], DOC);
        assert_eq!(delivery["session_id"], "");
        assert_eq!(delivery["room_id"], "!other:localhost");
    }

    #[test]
    fn an_unknown_event_type_or_missing_encryption_is_not_delivered() {
        let content = content(ProductEventKind::Playback);
        let raw = raw_event(
            "org.lightning.arbitrary",
            "$control:localhost",
            "@bob:localhost",
            content.clone(),
        );
        assert_eq!(
            delivery_from_raw(
                "org.lightning.arbitrary",
                ROOM,
                &raw,
                false,
                false,
                false,
            ),
            Err(Refusal::UnknownType)
        );
        let raw = json!({ "content": content }).to_string();
        assert_eq!(
            delivery_from_raw(
                ProductEventKind::Playback.event_type(),
                ROOM,
                &raw,
                false,
                false,
                false,
            ),
            Err(Refusal::InvalidEventId)
        );
    }
}
